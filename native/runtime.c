// C side of the Garnet web runtime (see ../src/garnet-web.cr).
//
// Crystal's wasm32-wasi stdlib is linked against Emscripten's libc here.
// This file provides the wasi-libc entry points Crystal expects, converts the
// structures whose layouts differ, drives the browser frame loop and decides
// when the Boehm collector may run.
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <malloc.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/stack.h>
#include <wasi/api.h>
#include <GLFW/glfw3.h>

#include "gc.h"
#include "gc_mark.h"
#include "gc_typed.h"

// --- wasi-libc entry points -------------------------------------------------

// Crystal's `_start` calls these; Emscripten calls `main` itself instead.
int __main_void(void) { return 0; }
void __wasm_call_dtors(void) {}

void garnet_wasi_proc_exit(int code) { __wasi_proc_exit(code); }

// Directory listing over Emscripten's POSIX file system (Crystal's WASI
// directories need preopens Emscripten lacks). *type* is 1 for a directory,
// 0 for anything else and -1 when unknown or a symbolic link.
void *garnet_dir_open(const char *path) { return opendir(path); }

const char *garnet_dir_next(void *dir, int *type) {
  struct dirent *entry = readdir((DIR *)dir);
  if (!entry) return NULL;
  *type = entry->d_type == DT_DIR ? 1 : (entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK) ? -1 : 0;
  return entry->d_name;
}

void garnet_dir_rewind(void *dir) { rewinddir((DIR *)dir); }

int garnet_dir_close(void *dir) { return closedir((DIR *)dir); }

int garnet_wasi_random_get(uint8_t *buf, uint32_t len) {
  return __wasi_random_get(buf, len);
}

// wasi-libc's `struct stat`, as declared in Crystal's lib_c/wasm32-wasi.
struct garnet_wasi_stat {
  uint64_t st_dev;
  uint64_t st_ino;
  uint64_t st_nlink;
  uint32_t st_mode;
  uint32_t st_uid;
  uint32_t st_gid;
  uint32_t pad0;
  uint64_t st_rdev;
  int64_t st_size;
  long st_blksize;
  int64_t st_blocks;
  struct timespec st_atim;
  struct timespec st_mtim;
  struct timespec st_ctim;
  long long reserved[3];
};

static int convert_stat(int result, const struct stat *from, struct garnet_wasi_stat *to) {
  if (result != 0) return result;
  memset(to, 0, sizeof(*to));
  to->st_dev = from->st_dev;
  to->st_ino = from->st_ino;
  to->st_nlink = from->st_nlink;
  to->st_mode = from->st_mode; // S_IF* and permission bits match
  to->st_uid = from->st_uid;
  to->st_gid = from->st_gid;
  to->st_rdev = from->st_rdev;
  to->st_size = from->st_size;
  to->st_blksize = from->st_blksize;
  to->st_blocks = from->st_blocks;
  to->st_atim = from->st_atim;
  to->st_mtim = from->st_mtim;
  to->st_ctim = from->st_ctim;
  return 0;
}

int garnet_wasi_stat(const char *path, struct garnet_wasi_stat *out) {
  struct stat native;
  return convert_stat(stat(path, &native), &native, out);
}

int garnet_wasi_lstat(const char *path, struct garnet_wasi_stat *out) {
  struct stat native;
  return convert_stat(lstat(path, &native), &native, out);
}

int garnet_wasi_fstat(int fd, struct garnet_wasi_stat *out) {
  struct stat native;
  return convert_stat(fstat(fd, &native), &native, out);
}

// wasi-libc's open flags (Crystal's lib_c/wasm32-wasi/c/fcntl.cr).
#define WASI_O_APPEND 0x1
#define WASI_O_NONBLOCK 0x4
#define WASI_O_SYNC 0x10
#define WASI_O_CREAT (1 << 12)
#define WASI_O_EXCL (4 << 12)
#define WASI_O_TRUNC (8 << 12)
#define WASI_O_NOFOLLOW 0x01000000
#define WASI_O_RDONLY 0x04000000
#define WASI_O_WRONLY 0x10000000

int garnet_wasi_open(const char *path, int wasi_flags, ...) {
  va_list args;
  va_start(args, wasi_flags);
  mode_t mode = va_arg(args, int);
  va_end(args);

  int read = wasi_flags & WASI_O_RDONLY, write = wasi_flags & WASI_O_WRONLY;
  int flags = read && write ? O_RDWR : write ? O_WRONLY : O_RDONLY;
  if (wasi_flags & WASI_O_APPEND) flags |= O_APPEND;
  if (wasi_flags & WASI_O_NONBLOCK) flags |= O_NONBLOCK;
  if (wasi_flags & WASI_O_SYNC) flags |= O_SYNC;
  if (wasi_flags & WASI_O_CREAT) flags |= O_CREAT;
  if (wasi_flags & WASI_O_EXCL) flags |= O_EXCL;
  if (wasi_flags & WASI_O_TRUNC) flags |= O_TRUNC;
  if (wasi_flags & WASI_O_NOFOLLOW) flags |= O_NOFOLLOW;
  return open(path, flags | O_CLOEXEC, mode);
}

// --- Garbage collection -----------------------------------------------------
//
// WebAssembly keeps locals and the operand stack outside linear memory, so a
// conservative collector cannot see pointers that live only there.
// build-game post-processes the module with Binaryen's --flatten and
// --spill-pointers passes, which copy pointer-sized locals to the
// linear-memory stack around calls, so Boehm sees every root and may collect
// at any allocation, as natively.
//
// The rest of this file deals with the other half of the problem: on wasm32
// ordinary numbers are plausible heap addresses, and a conservative collector
// keeps whatever they point into alive. Natively 64-bit addresses make that
// vanishingly rare; here it kept gigabytes of garbage. See "Heap placement",
// "Semi-precise object scanning" and "Typed buffers" below, and the GC,
// Array, Pointer and Hash changes in garnet-web.cr.

extern char __global_base[], __rodata_end[], __data_end[];

static size_t collections;
static void setup_crystal_kind(void);

// The heap's address window (see Heap placement below).
#define HEAP_LOW 0x48000000u
#define HEAP_HIGH 0xBC000000u
// Infinity (0x7F800000), NaN (0x7FC00000) and -0.0f (0x80000000) are common
// float values; the heap skips the band around them.
#define SPECIAL_FLOATS_LOW 0x7F800000u
#define SPECIAL_FLOATS_HIGH 0x80100000u

static void count_collection(GC_EventType event) {
  if (event == GC_EVENT_END) collections++;
}

__attribute__((constructor)) static void garnet_gc_setup(void) {
  GC_set_on_collection_event(count_collection);
  setup_crystal_kind();
  // bdwgc's Emscripten configuration scans no static data, but Crystal's
  // globals, class variables and constants live in the data segment. Only its
  // writable part can hold heap pointers: read-only data (string literals,
  // tables) comes first, and its bytes were pinning garbage, e.g. "endS" is
  // 0x53646e65.
  GC_add_roots(__rodata_end, __data_end);
  // Collect harder as the heap nears the end of its address window instead
  // of failing to grow.
  GC_set_max_heap_size(HEAP_HIGH - HEAP_LOW);
}

EMSCRIPTEN_KEEPALIVE size_t garnet_web_collections(void) { return collections; }

// Memory diagnostics for the page: GC heap, free GC bytes, live GC bytes after
// the last collection estimate, and bytes C code holds through malloc.
static double stats[4];
EMSCRIPTEN_KEEPALIVE double *garnet_web_memory_stats(void) {
  struct mallinfo info = mallinfo();
  stats[0] = (double)GC_get_heap_size();
  stats[1] = (double)GC_get_free_bytes();
  stats[2] = (double)(GC_get_heap_size() - GC_get_free_bytes() - GC_get_unmapped_bytes());
  stats[3] = (double)info.uordblks;
  return stats;
}

// --- Retention diagnostics (GARNET_WEB_GC_DEBUG builds) ---------------------

#ifdef GARNET_WEB_GC_DEBUG
#include "gc_backptr.h"

static const char *ref_kind_name(GC_ref_kind kind) {
  switch (kind) {
  case GC_UNREFERENCED: return "unreferenced";
  case GC_NO_SPACE: return "no-debug-info";
  case GC_REFD_FROM_ROOT: return "ROOT (static data)";
  case GC_REFD_FROM_REG: return "STACK/register";
  case GC_REFD_FROM_HEAP: return "heap";
  case GC_FINALIZER_REFD: return "FINALIZER queue";
  }
  return "?";
}

// Collects, then prints the reference chain of `count` random live objects.
// Each line: object user address, size, the offset the referring pointer hits,
// and the object's first words (a Crystal object starts with its type id).
// Must be called from JS between frames.
EMSCRIPTEN_KEEPALIVE void garnet_web_backtraces(int count) {
  GC_enable();
  GC_gcollect();
  for (int n = 0; n < count; n++) {
    void *current = GC_generate_random_valid_address();
    if (!current) { emscripten_log(EM_LOG_CONSOLE, "no address"); continue; }
    current = GC_base(current);
    emscripten_log(EM_LOG_CONSOLE, "--- sample %d", n);
    for (int depth = 0; depth < 40 && current; depth++) {
      void *base = 0;
      size_t offset = 0;
      GC_ref_kind kind = GC_get_back_ptr_info(current, &base, &offset);
      size_t size = GC_size(current);
      unsigned *words = (unsigned *)((char *)current + 24); // user data after the 24-byte debug header
      emscripten_log(EM_LOG_CONSOLE, "  %p size %u words %08x %08x %08x %08x <- %s base %p off %u",
                     current, (unsigned)size, words[0], words[1], words[2], words[3],
                     ref_kind_name(kind), base, (unsigned)offset);
      if (kind != GC_REFD_FROM_HEAP) {
        if (kind == GC_REFD_FROM_ROOT && base)
          emscripten_log(EM_LOG_CONSOLE, "  root word value %08x at %p", *(unsigned *)((char *)base + offset), base);
        break;
      }
      current = GC_base(base);
    }
  }
}
#endif

// --- Retention tracer (GARNET_WEB_GC_TRACE builds) --------------------------
//
// Explains why objects stay alive without bdwgc's debug headers, whose hidden
// back pointers are themselves plausible addresses on wasm32. After a full
// collection it walks the reachable objects, counts instances of a Crystal type
// (an object's first word is its type id), then for a few of them repeatedly
// finds a referrer by scanning every reachable pointer-containing object and
// the data segment for a word that points into the current object.

#ifdef GARNET_WEB_GC_TRACE
#include "gc_mark.h"

void garnet_web_type_name(int id, char *buffer, int size); // gc_trace.cr

typedef struct {
  unsigned type_id;
  void *found[4096];
  size_t count;
} type_census;

static void census_object(void *obj, size_t bytes, void *data) {
  type_census *census = data;
  if (census->type_id == 0xFFFFFFFEu || census->type_id == 0xFFFFFFFDu) {
    // Large pointer-free blocks (mesh and image data) instead of a type:
    // -2 is 64 KB and up, -3 is 8 MB and up.
    size_t minimum = census->type_id == 0xFFFFFFFDu ? (8u << 20) : 65536;
    if (bytes < minimum || GC_get_kind_and_size(obj, NULL) != 0) return;
  } else {
    if (bytes < 8 || GC_get_kind_and_size(obj, NULL) == 0) return;
    if (*(unsigned *)obj != census->type_id) return;
  }
  if (census->count < sizeof(census->found) / sizeof(census->found[0])) census->found[census->count] = obj;
  census->count++;
}

typedef struct {
  char *target;
  size_t target_size;
  void **visited;
  int visited_count;
  void *referrer;
  size_t referrer_size;
  size_t offset;
  unsigned word;
} referrer_search;

int garnet_web_word_ignored(GC_word *object, size_t index); // semi-precise section
int garnet_web_layout_size(unsigned id);

static void search_object(void *obj, size_t bytes, void *data) {
  referrer_search *search = data;
  if (search->referrer || obj == search->target) return;
  for (int v = 0; v < search->visited_count; v++)
    if (search->visited[v] == obj) return;
  if (GC_get_kind_and_size(obj, NULL) == 0) return; // pointer-free
  unsigned *words = obj;
  for (size_t i = 0; i < bytes / 4; i++) {
    char *p = (char *)(uintptr_t)words[i];
    if (p >= search->target && p < search->target + search->target_size) {
      if (garnet_web_word_ignored((GC_word *)obj, i)) continue; // the collector skips it too
      search->referrer = obj;
      search->referrer_size = bytes;
      search->offset = i * 4;
      search->word = words[i];
      return;
    }
  }
}

static const char *type_label(void *obj, char *buffer) {
  garnet_web_type_name((int)*(unsigned *)obj, buffer, 96);
  return buffer;
}

static unsigned long long allocation_bytes[33][3], allocation_counts[33][3];

void garnet_web_note_allocation(size_t size, int atomic) {
  int bits = 0;
  while (bits < 32 && ((size_t)1 << bits) <= size) bits++;
  allocation_bytes[bits][atomic] += size;
  allocation_counts[bits][atomic] += 1;
}

// Prints and resets the allocation histogram since the last report.
EMSCRIPTEN_KEEPALIVE void garnet_web_allocation_report(void) {
  for (int bits = 0; bits <= 32; bits++)
    for (int atomic = 0; atomic < 3; atomic++) {
      if (!allocation_counts[bits][atomic]) continue;
      emscripten_log(EM_LOG_CONSOLE, "alloc <2^%d %s: %llu x, %.1f MB", bits, atomic == 2 ? "REALLOC-grow" : atomic ? "atomic" : "scanned",
                     allocation_counts[bits][atomic], allocation_bytes[bits][atomic] / 1048576.0);
      allocation_counts[bits][atomic] = allocation_bytes[bits][atomic] = 0;
    }
}

static unsigned long long live_bytes[33][2], live_counts[33][2];

static void live_object(void *obj, size_t bytes, void *data) {
  (void)data;
  int atomic = GC_get_kind_and_size(obj, NULL) == 0;
  int bits = 0;
  while (bits < 32 && ((size_t)1 << bits) <= bytes) bits++;
  live_bytes[bits][atomic] += bytes;
  live_counts[bits][atomic] += 1;
}

// After a full collection, prints reachable bytes by power-of-two size.
EMSCRIPTEN_KEEPALIVE void garnet_web_live_histogram(void) {
  memset(live_bytes, 0, sizeof live_bytes);
  memset(live_counts, 0, sizeof live_counts);
  GC_gcollect();
  GC_enumerate_reachable_objects_inner(live_object, NULL);
  for (int bits = 0; bits <= 32; bits++)
    for (int atomic = 0; atomic < 2; atomic++)
      if (live_counts[bits][atomic] && live_bytes[bits][atomic] > (1 << 20))
        emscripten_log(EM_LOG_CONSOLE, "live <2^%d %s: %llu x, %.1f MB", bits, atomic ? "atomic" : "scanned",
                       live_counts[bits][atomic], live_bytes[bits][atomic] / 1048576.0);
}

EMSCRIPTEN_KEEPALIVE void garnet_web_trace(int type_id, int samples, int depth) {
  static type_census census;
  char name[96];
  census.type_id = (unsigned)type_id;
  census.count = 0;
  GC_enable();
  GC_gcollect();
  GC_enumerate_reachable_objects_inner(census_object, &census);
  emscripten_log(EM_LOG_CONSOLE, "trace: %u live objects of type %x (%s)", (unsigned)census.count,
                 (unsigned)type_id, census.count ? type_label(census.found[0], name) : "-");
  size_t stored = census.count < 4096 ? census.count : 4096;
  for (int s = 0; s < samples && stored; s++) {
    void *current = census.found[(size_t)s * stored / (size_t)samples];
    void *visited[64];
    int visited_count = 0;
    emscripten_log(EM_LOG_CONSOLE, "trace sample %d: %p", s, current);
    for (int d = 0; d < depth; d++) {
      referrer_search search = {0};
      search.target = current;
      search.target_size = GC_size(current);
      visited[visited_count++] = current;
      search.visited = visited;
      search.visited_count = visited_count;
      GC_enumerate_reachable_objects_inner(search_object, &search);
      if (!search.referrer) {
        // Not referenced from the heap: look in the data segment.
        for (unsigned *w = (unsigned *)__rodata_end; w < (unsigned *)__data_end; w++) {
          char *p = (char *)(uintptr_t)*w;
          if (p >= search.target && p < search.target + search.target_size) {
            emscripten_log(EM_LOG_CONSOLE, "  <- DATA SEGMENT word %08x at %p", *w, (void *)w);
            break;
          }
        }
        uintptr_t sp = emscripten_stack_get_current(), base = emscripten_stack_get_base();
        uintptr_t end = emscripten_stack_get_end();
        for (unsigned *w = (unsigned *)end; w < (unsigned *)base; w++) {
          char *p = (char *)(uintptr_t)*w;
          if (p >= search.target && p < search.target + search.target_size) {
            emscripten_log(EM_LOG_CONSOLE, "  <- STACK %s word %08x at %p (sp %p base %p)",
                           (uintptr_t)w >= sp ? "live" : "DEAD", *w, (void *)w, (void *)sp, (void *)base);
            break;
          }
        }
        emscripten_log(EM_LOG_CONSOLE, "  (no heap referrer; root or stack)");
        break;
      }
      unsigned first = *(unsigned *)search.referrer;
      emscripten_log(EM_LOG_CONSOLE, "  <- %p size %u kind %d layout %d type %x %s +%u word %08x (%s)", search.referrer,
                     (unsigned)search.referrer_size, GC_get_kind_and_size(search.referrer, NULL),
                     garnet_web_layout_size(first), first, type_label(search.referrer, name),
                     (unsigned)search.offset, search.word,
                     (char *)(uintptr_t)search.word == (char *)current ? "start" : "INTERIOR");
      current = search.referrer;
      if (visited_count >= 63) break;
    }
  }
}
#endif

// --- Heap placement ---------------------------------------------------------
//
// bdwgc is conservative: a scanned word that holds a heap address keeps that
// object alive. On wasm32 two kinds of non-pointer words looked like heap
// addresses all the time:
// - Ordinary integers and small floats. Below 0x48000000 lie every integer up
//   to 1.2 billion and every positive float below 131072.
// - bdwgc's own hidden pointers. Finalizer and weak-reference tables store
//   each object address "hidden" so the table does not keep it alive. Stock
//   bdwgc hides with ~p, which on wasm32 is just another heap address, so
//   every WeakRef and finalizer pinned some unrelated object; the renderer
//   makes one of each per uploaded stream, and the heap grew without bound.
//
// build-web links with --wrap=sbrk so the heap (bdwgc's and malloc's, which
// accept a gap) lives only in [0x48000000, 0xBC000000), and builds bdwgc with
// GC_HIDE_POINTER(p) = p ^ 0x80000000, which maps that range onto
// [0xC8000000, 2^32) and [0, 0x3C000000): never a heap address. The window
// stops below 0xBC000000, where common negative floats (-1.0f is 0xBF800000)
// would point, and skips the infinity, NaN and -0.0f band in the middle. Skipped pages
// below the range are never touched, so they cost address space, not memory.
// garnet-web.cr keeps stored hashes and cache keys at or above 0xF0000000.

void *__real_sbrk(intptr_t increment);


void *__wrap_sbrk(intptr_t increment) {
  if (increment <= 0) return __real_sbrk(increment);
  uintptr_t brk = (uintptr_t)__real_sbrk(0);
  if (brk < HEAP_LOW) {
    if (__real_sbrk((intptr_t)(HEAP_LOW - brk)) == (void *)-1) return (void *)-1;
    brk = HEAP_LOW;
  }
  if (brk < SPECIAL_FLOATS_HIGH && brk + (uintptr_t)increment > SPECIAL_FLOATS_LOW) {
    if (__real_sbrk((intptr_t)(SPECIAL_FLOATS_HIGH - brk)) == (void *)-1) return (void *)-1;
    brk = SPECIAL_FLOATS_HIGH;
  }
  if (brk + (uintptr_t)increment > HEAP_HIGH) {
    errno = ENOMEM;
    return (void *)-1;
  }
  return __real_sbrk(increment);
}

// --- Semi-precise object scanning --------------------------------------------
//
// On wasm32 every number in a scanned object is a plausible heap address. The
// low and high halves of Float64 fields are effectively random, and they kept
// garbage alive: game objects' position and timer fields pinned 16 MB images
// that were long dead. garnet-web.cr registers, for each concrete Crystal
// class, which instance variables can never hold a pointer (Crystal's own
// `has_inner_pointers?`). Pointer-containing allocations use a custom kind
// whose mark procedure skips those words when an object's first word is a
// registered type id and its size matches that class. A closure or buffer can
// start with a small integer that equals some type id, so a skipped word that
// holds the exact start of an object still counts: real pointers almost always
// do, stray numbers almost never. Everything else is scanned conservatively.

typedef struct {
  uint32_t size;  // instance size in bytes
  uint32_t words; // words described by skip
  uint32_t *skip; // bit i set: word i never holds a pointer
} class_layout;

static class_layout *layouts;
static uint32_t layout_count;
static int crystal_kind = -1;

EMSCRIPTEN_KEEPALIVE void garnet_web_register_numeric_field(int type_id, int instance_size, int offset, int length) {
  if (type_id < 0 || instance_size <= 0 || length <= 0 || offset < 0) return;
  if ((uint32_t)type_id >= layout_count) {
    uint32_t count = layout_count ? layout_count : 1024;
    while (count <= (uint32_t)type_id) count *= 2;
    layouts = realloc(layouts, count * sizeof(class_layout));
    memset(layouts + layout_count, 0, (count - layout_count) * sizeof(class_layout));
    layout_count = count;
  }
  class_layout *layout = &layouts[type_id];
  if (!layout->skip) {
    layout->size = (uint32_t)instance_size;
    layout->words = ((uint32_t)instance_size + 3) / 4;
    layout->skip = calloc((layout->words + 31) / 32, sizeof(uint32_t));
  }
  // A pointer field always fills a whole aligned word, so a word that
  // overlaps a numeric field cannot hold one.
  for (int byte = offset; byte < offset + length && byte < instance_size; byte++) {
    uint32_t word = (uint32_t)byte / 4;
    layout->skip[word / 32] |= 1u << (word % 32);
  }
}

// The largest block bdwgc hands out for a request of *size* bytes: it adds a
// byte, rounds to its 8-byte granule and then up to a size class, which for
// mid-sized objects can add about a fifth (a 256-byte Person gets 304).
static inline size_t max_rounded_size(size_t size) { return size + size / 4 + 16; }

static struct GC_ms_entry *mark_crystal_object(GC_word *addr, struct GC_ms_entry *msp,
                                               struct GC_ms_entry *limit, GC_word env) {
  (void)env;
  size_t words = GC_size(addr) / sizeof(GC_word);
  const class_layout *layout = NULL;
  if (words) {
    uint32_t id = (uint32_t)addr[0];
    if (id < layout_count && layouts[id].skip) {
      size_t bytes = words * sizeof(GC_word);
      if (bytes >= layouts[id].size && bytes <= max_rounded_size(layouts[id].size)) layout = &layouts[id];
    }
  }
  for (size_t i = 0; i < words; i++) {
    void *p = (void *)addr[i];
    if (layout && i < layout->words && (layout->skip[i / 32] >> (i % 32) & 1)) {
      if ((GC_word)p < (GC_word)GC_least_plausible_heap_addr ||
          (GC_word)p > (GC_word)GC_greatest_plausible_heap_addr || GC_base(p) != p)
        continue;
    }
    msp = GC_MARK_AND_PUSH(p, msp, limit, (void **)&addr[i]);
  }
  return msp;
}

int garnet_web_layout_size(unsigned id) {
  return id < layout_count && layouts[id].skip ? (int)layouts[id].size : -1;
}

// Whether mark_crystal_object skips word *index* of *addr* (for the tracer).
int garnet_web_word_ignored(GC_word *addr, size_t index) {
  if (GC_get_kind_and_size(addr, NULL) != crystal_kind) return 0;
  size_t words = GC_size(addr) / sizeof(GC_word);
  uint32_t id = (uint32_t)addr[0];
  if (!words || id >= layout_count || !layouts[id].skip) return 0;
  size_t bytes = words * sizeof(GC_word);
  if (bytes < layouts[id].size || bytes > max_rounded_size(layouts[id].size)) return 0;
  if (index >= layouts[id].words || !(layouts[id].skip[index / 32] >> (index % 32) & 1)) return 0;
  void *p = (void *)addr[index];
  return !((GC_word)p >= (GC_word)GC_least_plausible_heap_addr &&
           (GC_word)p <= (GC_word)GC_greatest_plausible_heap_addr && GC_base(p) == p);
}

static void setup_crystal_kind(void) {
  crystal_kind = (int)GC_new_kind(GC_new_free_list(), GC_MAKE_PROC(GC_new_proc(mark_crystal_object), 0), 0, 1);
}

// Pointer-containing allocations for Crystal's GC.malloc (garnet-web.cr).
EMSCRIPTEN_KEEPALIVE void *garnet_web_malloc(size_t size) { return GC_generic_malloc(size, crystal_kind); }

// Large pointer-containing blocks honour only pointers into their first block.
EMSCRIPTEN_KEEPALIVE void *garnet_web_malloc_large(size_t size) {
  return GC_generic_malloc_ignore_off_page(size, crystal_kind);
}

EMSCRIPTEN_KEEPALIVE int garnet_web_crystal_kind(void) { return crystal_kind; }

// --- Typed buffers -------------------------------------------------------------
//
// The same idea for buffers, which have no type header: garnet-web.cr's
// Pointer(T).malloc describes struct element types that mix pointers and
// numbers (hash entries, draw lists, component storage), and allocates them
// with bdwgc's explicitly typed arrays, which scan only each element's pointer
// words. Descriptors are cached by element type id.

typedef struct {
  uint32_t words;     // element size in words
  GC_word *bitmap;    // bit i set: word i may hold a pointer
  GC_descr descriptor;
  int state;          // 0 unknown, 1 being described, 2 ready
} element_layout;

static element_layout *elements;
static uint32_t element_count;

static element_layout *element(int type_id) {
  if (type_id < 0) return NULL;
  if ((uint32_t)type_id >= element_count) {
    uint32_t count = element_count ? element_count : 1024;
    while (count <= (uint32_t)type_id) count *= 2;
    elements = realloc(elements, count * sizeof(element_layout));
    memset(elements + element_count, 0, (count - element_count) * sizeof(element_layout));
    element_count = count;
  }
  return &elements[type_id];
}

// Returns the descriptor for *type_id*, or 0 when it has not been described.
EMSCRIPTEN_KEEPALIVE GC_descr garnet_web_element_descriptor(int type_id) {
  element_layout *layout = element(type_id);
  return layout && layout->state == 2 ? layout->descriptor : 0;
}

EMSCRIPTEN_KEEPALIVE void garnet_web_element_begin(int type_id, int element_size) {
  element_layout *layout = element(type_id);
  if (!layout || layout->state) return;
  layout->state = 1;
  layout->words = (uint32_t)(element_size + 3) / 4;
  layout->bitmap = calloc((layout->words + 31) / 32, sizeof(GC_word));
}

// Marks [offset, offset + length) of the element as possibly holding pointers.
EMSCRIPTEN_KEEPALIVE void garnet_web_element_pointers(int type_id, int offset, int length) {
  element_layout *layout = element(type_id);
  if (!layout || layout->state != 1) return;
  for (int word = offset / 4; word * 4 < offset + length && (uint32_t)word < layout->words; word++)
    layout->bitmap[word / 32] |= (GC_word)1 << (word % 32);
}

EMSCRIPTEN_KEEPALIVE void garnet_web_element_end(int type_id) {
  element_layout *layout = element(type_id);
  if (!layout || layout->state != 1) return;
  layout->descriptor = GC_make_descriptor(layout->bitmap, layout->words);
  layout->state = 2;
}

EMSCRIPTEN_KEEPALIVE void *garnet_web_typed_calloc(size_t count, size_t element_size, GC_descr descriptor) {
  return GC_calloc_explicitly_typed(count, element_size, descriptor);
}

// --- Frame loop -------------------------------------------------------------

void garnet_web_frame(void); // Crystal, garnet-web.cr

static void tick(void) { garnet_web_frame(); }

void garnet_web_run(void) {
  // 0 fps follows requestAnimationFrame. Simulating an infinite loop returns
  // to the browser through a JavaScript exception, so code after the call
  // that started the loop, including `ensure` blocks, never runs.
  emscripten_set_main_loop(tick, 0, 1);
}

// --- Focus ----------------------------------------------------------------------
//
// Emscripten's GLFW never updates GLFW_FOCUSED (it stays false) and never calls
// the focus callback, so the platform host asks here instead (see
// garnet-platform-glfw's GLFWHost#focused?). Pads are ignored while unfocused.

static int page_focused = -1;

static bool on_focus_change(int type, const EmscriptenFocusEvent *event, void *data) {
  (void)event; (void)data;
  page_focused = type == EMSCRIPTEN_EVENT_FOCUS;
  return false;
}

EMSCRIPTEN_KEEPALIVE int garnet_web_focused(void) {
  if (page_focused < 0) {
    page_focused = EM_ASM_INT({ return document.hasFocus() ? 1 : 0; });
    emscripten_set_focus_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, NULL, false, on_focus_change);
    emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, NULL, false, on_focus_change);
  }
  return page_focused;
}

// --- GLFW 3.3 calls missing from Emscripten's GLFW ---------------------------

int glfwGetError(const char **description) {
  if (description) *description = NULL;
  return GLFW_NO_ERROR;
}

// Maps a browser "standard" gamepad onto GLFW's gamepad layout.
int glfwGetGamepadState(int jid, GLFWgamepadstate *state) {
  if (emscripten_sample_gamepad_data() != EMSCRIPTEN_RESULT_SUCCESS) return GLFW_FALSE;
  if (jid >= emscripten_get_num_gamepads()) return GLFW_FALSE;
  EmscriptenGamepadEvent pad;
  if (emscripten_get_gamepad_status(jid, &pad) != EMSCRIPTEN_RESULT_SUCCESS) return GLFW_FALSE;
  if (!pad.connected || strcmp(pad.mapping, "standard") != 0) return GLFW_FALSE;

  // Standard mapping button index for each GLFW gamepad button.
  static const int buttons[GLFW_GAMEPAD_BUTTON_LAST + 1] = {
      0,  // A
      1,  // B
      2,  // X
      3,  // Y
      4,  // left bumper
      5,  // right bumper
      8,  // back
      9,  // start
      16, // guide
      10, // left thumb
      11, // right thumb
      12, // dpad up
      15, // dpad right
      13, // dpad down
      14, // dpad left
  };
  for (int i = 0; i <= GLFW_GAMEPAD_BUTTON_LAST; i++) {
    int b = buttons[i];
    state->buttons[i] = b < pad.numButtons && pad.digitalButton[b] ? GLFW_PRESS : GLFW_RELEASE;
  }
  for (int i = 0; i < 4; i++) state->axes[i] = i < pad.numAxes ? (float)pad.axis[i] : 0.0f;
  // Triggers are analog buttons 6 and 7 (0..1); GLFW reports -1..1.
  state->axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = pad.numButtons > 6 ? (float)pad.analogButton[6] * 2.0f - 1.0f : -1.0f;
  state->axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = pad.numButtons > 7 ? (float)pad.analogButton[7] * 2.0f - 1.0f : -1.0f;
  return GLFW_TRUE;
}
