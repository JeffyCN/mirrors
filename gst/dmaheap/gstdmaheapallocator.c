#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>

#include <linux/dma-heap.h>

#include "gstdmaheapallocator.h"

GST_DEBUG_CATEGORY (gst_dma_heap_allocator_debug);
#define GST_CAT_DEFAULT gst_dma_heap_allocator_debug

/* Which heap device a memory was allocated from, kept on the memory
 * itself: elements create one heap allocator each, so the allocator a
 * memory names does not tell memories of the same heap device apart. */
typedef struct
{
  dev_t dev;
  dev_t rdev;
} GstDmaHeapDevice;

static GQuark
heap_device_quark (void)
{
  static GQuark quark = 0;

  if (!quark)
    quark = g_quark_from_static_string ("gst-dma-heap-device");

  return quark;
}

static gint
compare_heap_names (gconstpointer a, gconstpointer b)
{
  return g_strcmp0 (*((gchar * const *) a), *((gchar * const *) b));
}

/* Pick the heap for callers that did not name one.
 *
 * Nothing in user space reports the kind of memory a heap hands out: the
 * kernel documents the heap name as the only discriminant, and no ioctl
 * or sysfs attribute answers "is this CMA".  A reserved-memory pool shows
 * up under whatever its device-tree node is called, so the name cannot be
 * hardcoded either.  Enumerate the device directory and take the first
 * device that is not a virtually contiguous heap; sorting keeps the
 * choice stable because the directory order is not.
 *
 * Returns the heap name, or NULL when nothing suitable exists. */
static gchar *
pick_default_heap (void)
{
  GDir *dir;
  const gchar *name;
  GPtrArray *candidates;
  gchar *picked;
  GError *error = NULL;
  guint i;

  dir = g_dir_open (GST_DMA_HEAP_ROOT, 0, &error);
  if (!dir) {
    GST_ERROR ("cannot read %s: %s", GST_DMA_HEAP_ROOT, error->message);
    g_clear_error (&error);
    return NULL;
  }

  candidates = g_ptr_array_new_with_free_func (g_free);

  while ((name = g_dir_read_name (dir))) {
    struct stat st;
    gchar *path;
    gboolean device;

    if (g_str_has_prefix (name, GST_DMA_HEAP_NON_CONTIG_PREFIX)) {
      GST_DEBUG ("skipping non-contiguous heap %s", name);
      continue;
    }

    /* Only a device is a heap. */
    path = g_strdup_printf ("%s/%s", GST_DMA_HEAP_ROOT, name);
    device = stat (path, &st) == 0 && S_ISCHR (st.st_mode);
    g_free (path);
    if (!device) {
      GST_DEBUG ("skipping %s: not a device", name);
      continue;
    }

    g_ptr_array_add (candidates, g_strdup (name));
  }
  g_dir_close (dir);

  for (i = 0; i < candidates->len; i++)
    GST_INFO ("dma heap candidate: %s", (gchar *) candidates->pdata[i]);

  if (candidates->len == 0) {
    GST_ERROR ("no dma heap to use in %s", GST_DMA_HEAP_ROOT);
    g_ptr_array_free (candidates, TRUE);
    return NULL;
  }

  g_ptr_array_sort (candidates, compare_heap_names);
  picked = g_strdup (candidates->pdata[0]);
  g_ptr_array_free (candidates, TRUE);

  return picked;
}

static void gst_dma_heap_allocator_class_init (GstDmaHeapAllocatorClass *
    klass);
static void gst_dma_heap_allocator_init (GstDmaHeapAllocator * self);
static gpointer gst_dma_heap_allocator_parent_class = NULL;

static void
gst_dma_heap_allocator_class_intern_init (gpointer klass)
{
  gst_dma_heap_allocator_parent_class = g_type_class_peek_parent (klass);
  gst_dma_heap_allocator_class_init (klass);
}

/* The rga and dmaheap plugins each build this file in, and GStreamer loads
 * plugins with local symbols: G_DEFINE_TYPE in both made the second one
 * loaded in a process fail to register the type and crash.  Whichever copy
 * comes first registers it; the other uses it. */
GType
gst_dma_heap_allocator_get_type (void)
{
  static gsize type = 0;

  if (g_once_init_enter (&type)) {
    GType t = g_type_from_name ("GstDmaHeapAllocator");

    if (!t)
      t = g_type_register_static_simple (GST_TYPE_DMABUF_ALLOCATOR,
          g_intern_static_string ("GstDmaHeapAllocator"),
          sizeof (GstDmaHeapAllocatorClass),
          (GClassInitFunc) gst_dma_heap_allocator_class_intern_init,
          sizeof (GstDmaHeapAllocator),
          (GInstanceInitFunc) gst_dma_heap_allocator_init, 0);
    /* Lost a race with the other copy. */
    if (!t)
      t = g_type_from_name ("GstDmaHeapAllocator");
    g_once_init_leave (&type, t);
  }

  return type;
}

static void
gst_dma_heap_allocator_finalize (GObject * object)
{
  GstDmaHeapAllocator *self = GST_DMA_HEAP_ALLOCATOR (object);

  g_free (self->heap_name);
  if (self->heap_fd >= 0)
    close (self->heap_fd);
  self->heap_fd = -1;

  G_OBJECT_CLASS (gst_dma_heap_allocator_parent_class)->finalize (object);
}

static GstMemory *
gst_dma_heap_allocator_alloc (GstAllocator * allocator, gsize size,
    GstAllocationParams * params)
{
  GstDmaHeapAllocator *self = GST_DMA_HEAP_ALLOCATOR (allocator);
  struct dma_heap_allocation_data data = { 0, };
  struct stat st;
  GstMemory *mem;
  gint fd;

  data.len = size;
  data.fd_flags = O_RDWR | O_CLOEXEC;

  if (ioctl (self->heap_fd, DMA_HEAP_IOCTL_ALLOC, &data)) {
    GST_ERROR_OBJECT (self, "dma_heap alloc of %" G_GSIZE_FORMAT
        " bytes failed: %s", size, g_strerror (errno));
    return NULL;
  }

  fd = (gint) data.fd;
  /* KEEP_MAPPED caches the userspace mapping for the lifetime of the
   * memory.  Without it every map/unmap pair re-issues mmap (and munmap
   * on release); for fault-mapped heaps such as CMA that also re-faults
   * every page of every frame, which costs milliseconds at 1080p.  The
   * per-map DMA_BUF_IOCTL_SYNC cache maintenance of the dmabuf allocator
   * is unaffected by this flag. */
  mem = gst_dmabuf_allocator_alloc_with_flags (GST_ALLOCATOR (self), fd,
      size, GST_FD_MEMORY_FLAG_KEEP_MAPPED);
  if (!mem) {
    close (fd);
    return NULL;
  }

  /* Note the heap device on the memory, for
   * gst_dma_heap_allocator_owns_memory(). */
  if (fstat (self->heap_fd, &st) == 0) {
    GstDmaHeapDevice device = { st.st_dev, st.st_rdev };
    gpointer copy = g_malloc (sizeof (device));

    memcpy (copy, &device, sizeof (device));
    gst_mini_object_set_qdata (GST_MINI_OBJECT (mem),
        heap_device_quark (), copy, g_free);
  }

  return mem;
}

/* Whether @mem was allocated from the heap @allocator serves.  The device
 * is asked for here rather than kept in the instance: plugins built apart
 * share this type by name, so the instance has the fields every build of
 * it has. */
gboolean
gst_dma_heap_allocator_owns_memory (GstAllocator * allocator, GstMemory * mem)
{
  GstDmaHeapAllocator *self = GST_DMA_HEAP_ALLOCATOR (allocator);
  GstDmaHeapDevice *from;
  struct stat st;

  if (!allocator)
    return FALSE;

  from = gst_mini_object_get_qdata (GST_MINI_OBJECT (mem),
      heap_device_quark ());

  return from && fstat (self->heap_fd, &st) == 0 &&
      from->dev == st.st_dev && from->rdev == st.st_rdev;
}

static void
gst_dma_heap_allocator_class_init (GstDmaHeapAllocatorClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GstAllocatorClass *allocator_class = GST_ALLOCATOR_CLASS (klass);

  gobject_class->finalize = gst_dma_heap_allocator_finalize;
  allocator_class->alloc = gst_dma_heap_allocator_alloc;
}

static void
gst_dma_heap_allocator_init (GstDmaHeapAllocator * self)
{
  GstAllocator *allocator = GST_ALLOCATOR (self);
  allocator->mem_type = GST_ALLOCATOR_DMABUF;
  self->heap_name = NULL;
  self->heap_fd = -1;
}

GstAllocator *
gst_dma_heap_allocator_new (const gchar * heap_name)
{
  GstDmaHeapAllocator *self;
  gchar *picked = NULL;
  const gchar *name = heap_name;
  gchar *path;

  /* The failed open below logs, and a log made before the category
   * exists crashes on GStreamer 1.28.8 when debugging is enabled. */
  GST_DEBUG_CATEGORY_INIT (gst_dma_heap_allocator_debug,
      "dmaheapallocator", 0, "DMA-BUF heaps allocator");

  /* An empty name selects the default heap discovered at runtime;
   * an explicitly named heap is never substituted. */
  if (!name || !*name) {
    picked = pick_default_heap ();
    if (!picked)
      return NULL;
    name = picked;
  } else if (strchr (name, '/')) {
    GST_ERROR ("'%s' is not a dma heap name", name);
    return NULL;
  }

  self = g_object_new (GST_TYPE_DMA_HEAP_ALLOCATOR, NULL);
  self->heap_name = g_strdup (name);

  path = g_strdup_printf ("%s/%s", GST_DMA_HEAP_ROOT, name);
  self->heap_fd = open (path, O_RDWR | O_CLOEXEC);
  if (self->heap_fd < 0) {
    GST_ERROR ("failed to open dma heap '%s': %s", path, g_strerror (errno));
    g_free (path);
    g_free (picked);
    gst_object_unref (self);
    return NULL;
  }

  GST_INFO ("opened dma heap %s (fd %d)", path, self->heap_fd);
  g_free (path);
  g_free (picked);

  return GST_ALLOCATOR (self);
}
