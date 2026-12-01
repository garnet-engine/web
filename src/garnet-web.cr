# Runs Crystal's wasm32-wasi standard library on Emscripten.
#
# Crystal only targets `wasm32-unknown-wasi`, and its stdlib binds wasi-libc.
# Emscripten provides WebGL2, GLFW, Web Audio and a preloaded file system, so
# the web build compiles Crystal for WASI and links the object with `emcc`.
# This file bridges the two C libraries; `native/runtime.c` holds the C side.
# The build's generated prelude requires it after the standard prelude.
{% skip_file unless flag?(:wasm32) %}

lib LibWasi
  # wasi-libc's `__wasi_*` names are plain functions, but Emscripten declares
  # them as imports from `wasi_snapshot_preview1`. The linker rejects the
  # module mismatch, so route them through runtime.c.
  fun proc_exit = garnet_wasi_proc_exit(code : Int32) : NoReturn
  fun random_get = garnet_wasi_random_get(buf : UInt8*, len : Size) : WasiError
end

lib LibC
  # Emscripten has no `errno` symbol; `Errno.value` uses this when present.
  fun __errno_location : Int*

  # `struct stat` and the `O_*` flags differ between wasi-libc and
  # Emscripten. runtime.c converts to the wasi-libc layout Crystal expects.
  fun stat = garnet_wasi_stat(path : Char*, buf : Stat*) : Int
  fun lstat = garnet_wasi_lstat(path : Char*, buf : Stat*) : Int
  fun fstat = garnet_wasi_fstat(fd : Int, buf : Stat*) : Int
  fun open = garnet_wasi_open(path : Char*, flags : Int, ...) : Int
end

lib LibGC
  fun get_kind_and_size = GC_get_kind_and_size(ptr : Void*, size : SizeT*) : Int32
  fun malloc_atomic_ignore_off_page = GC_malloc_atomic_ignore_off_page(size : SizeT) : Void*
end

module GC
  # Pointer-free blocks of 64 KB or more (decoded images, file contents,
  # mesh data) only honour heap pointers into their first 4 KB block. On wasm32
  # stray numbers are plausible addresses, and a 16 MB block covers 0.4% of the
  # address space, so nearly every big temporary used to be pinned by
  # something. Code that keeps a slice deep into such a buffer must also keep
  # its start (Crystal's own buffers do); pointers from the stack count anywhere.
  LARGE_ATOMIC_BYTES = 64 * 1024
  # Pointer-containing blocks get the same treatment from this size; shifted
  # arrays keep a root pointer (Array below).
  LARGE_BYTES = 64 * 1024

  def self.malloc_atomic(size : LibC::SizeT) : Void*
    size >= LARGE_ATOMIC_BYTES ? LibGC.malloc_atomic_ignore_off_page(size) : LibGC.malloc_atomic(size)
  end

  # GC_realloc would drop the first-block-only flag; grow large ones by hand.
  def self.realloc(pointer : Void*, size : LibC::SizeT) : Void*
    return LibGC.realloc(pointer, size) if pointer.null? || size < LARGE_ATOMIC_BYTES
    old_size = LibC::SizeT.new(0)
    kind = LibGC.get_kind_and_size(pointer, pointerof(old_size))
    return LibGC.realloc(pointer, size) unless kind == 0 || kind == Garnet::Web::LibGarnetWeb.crystal_kind
    return pointer if old_size >= size
    fresh = kind == 0 ? LibGC.malloc_atomic_ignore_off_page(size) : Garnet::Web::LibGarnetWeb.malloc_large(size)
    fresh.copy_from(pointer, old_size)
    fresh
  end

  # Pointer-containing blocks use runtime.c's semi-precise kind, which skips
  # the numeric fields `Garnet::Web.register_layouts` reports.
  def self.malloc(size : LibC::SizeT) : Void*
    size >= LARGE_BYTES ? Garnet::Web::LibGarnetWeb.malloc_large(size) : Garnet::Web::LibGarnetWeb.malloc(size)
  end

  # The stdlib's finalizer proc returns whatever `#finalize` returns. Native
  # ABIs ignore that, but WebAssembly traps on the signature mismatch when
  # bdwgc calls it, so return nil.
  private def self.add_finalizer_impl(object : T) forall T
    LibGC.register_finalizer_ignore_self(object.as(Void*),
      ->(obj, data) { obj.as(T).finalize; nil },
      nil, nil, nil)
    nil
  end
end

{% if flag?(:garnet_web_gc_debug) %}
  require "./garnet-web/gc_debug"
{% end %}
{% if flag?(:garnet_web_gc_debug) || flag?(:garnet_web_gc_trace) %}
  require "./garnet-web/gc_trace"
{% end %}

class Array(T)
  # `#shift` advances `@buffer` past the start of its allocation, leaving only
  # an interior pointer, which large pointer-free buffers do not honour (see GC
  # above). Keep a pointer to the start while shifted.
  @garnet_root = Pointer(T).null

  private def shift_buffer_by(n)
    previous_def
    @garnet_root = root_buffer
  end

  private def resize_to_capacity(capacity)
    previous_def
    @garnet_root = @offset_to_buffer == 0 ? Pointer(T).null : root_buffer
  end

  private def reset_buffer_to_root_buffer
    previous_def
    @garnet_root = Pointer(T).null
  end
end

struct Pointer(T)
  # Buffers of structs that mix pointers and numbers (hash entries, draw
  # lists, component storage) are allocated as bdwgc typed arrays that scan
  # only each element's pointer words; see "Typed buffers" in runtime.c.
  # Other buffers are unchanged.
  def self.malloc(size : Int = 1)
    raise ArgumentError.new("Negative Pointer#malloc size") if size < 0
    {% if T.struct? && !T.union? && T.has_inner_pointers? && T.instance_vars.any? { |ivar| !ivar.type.has_inner_pointers? } %}
      return malloc(0_u64) if size == 0
      Garnet::Web.typed_buffer(T, size.to_u64)
    {% else %}
      malloc(size.to_u64)
    {% end %}
  end

  # Growing a typed buffer must keep its typing, which GC_realloc would lose.
  def realloc(size : Int)
    raise ArgumentError.new("Negative size") if size < 0
    {% if T.struct? && !T.union? && T.has_inner_pointers? && T.instance_vars.any? { |ivar| !ivar.type.has_inner_pointers? } %}
      return Pointer(T).malloc(size) if null?
      old_bytes = LibC::SizeT.new(0)
      kind = LibGC.get_kind_and_size(self.as(Void*), pointerof(old_bytes))
      fresh = Pointer(T).malloc(size)
      # A typed array keeps its descriptor in its last word; large buffers
      # use the plain pointer kind instead (see Garnet::Web.typed_buffer).
      typed = kind != Garnet::Web::LibGarnetWeb.crystal_kind && kind > 1
      old = typed ? old_bytes.to_u64 - sizeof(Void*) : old_bytes.to_u64
      bytes = {old, size.to_u64 * sizeof(T)}.min
      fresh.as(UInt8*).copy_from(self.as(UInt8*), bytes)
      fresh
    {% else %}
      realloc(size.to_u64)
    {% end %}
  end
end

class Hash(K, V)
  # Entries store their 32-bit hash beside the key and value, where the
  # collector may scan it as a possible pointer, and a random 32-bit value is
  # often a plausible wasm32 heap address. The heap lives below 0xBC000000
  # (runtime.c), so forcing the top nibble keeps stored hashes out of it. Hash
  # indexes by the low bits, so lookups are unaffected.
  private def key_hash(key)
    previous_def | 0xF000_0000_u32
  end
end

class Fiber
  # Crystal's collection hook pushes the stacks of fibers that are not
  # running. Fiber switching is a stub on wasm32, so the main fiber can look
  # "not running" while it runs, and pushing its stack scanned the whole 16 MB
  # stack region, dead frames below the stack pointer included, whose stale
  # spilled pointers kept earlier frames' draw lists and meshes alive. Only one
  # fiber ever runs here, and bdwgc already scans the live part of its stack.
  def push_gc_roots : Nil
  end
end

class Crystal::EventLoop::Wasi
  # Crystal 1.19's WASI event loop raises NotImplementedError here.
  def open(path : String, flags : Int32, permissions : File::Permissions, blocking : Bool?) : {System::FileDescriptor::Handle, Bool} | Errno | WinError
    path.check_no_null_byte
    fd = LibC.open(path, flags, permissions)
    return Errno.value if fd == -1
    {fd, true}
  end
end

lib LibGarnetDir
  fun open = garnet_dir_open(path : UInt8*) : Void*
  fun next_entry = garnet_dir_next(dir : Void*, type : Int32*) : UInt8*
  fun rewind = garnet_dir_rewind(dir : Void*) : Void
  fun close = garnet_dir_close(dir : Void*) : Int32
end

# Crystal's WASI directories open paths relative to WASI preopens and read
# them with `fd_readdir`. Emscripten's file system has neither (and imports
# `__wasi_fd_close` from a module the linker rejects), so list directories
# with its POSIX `opendir`/`readdir` through runtime.c instead.
module Crystal::System::Dir
  def self.open(path : String) : Void*
    dir = LibGarnetDir.open(path.check_no_null_byte)
    raise ::File::Error.from_errno("Error opening directory", file: path) if dir.null?
    dir
  end

  def self.next_entry(dir : Void*, path) : Entry?
    Errno.value = Errno::NONE
    name = LibGarnetDir.next_entry(dir, out type)
    if name.null?
      raise ::File::Error.from_errno("Error reading directory entries", file: path) unless Errno.value.none?
      return nil
    end
    # type: 1 directory, 0 other, -1 unknown or a symbolic link.
    Entry.new(String.new(name), type == 1 ? true : (type == 0 ? false : nil), false)
  end

  def self.rewind(dir : Void*) : Nil
    LibGarnetDir.rewind(dir)
  end

  def self.info(dir : Void*, path) : ::File::Info
    ::File.info(path)
  end

  def self.close(dir : Void*, path) : Nil
    raise ::File::Error.from_errno("Error closing directory", file: path) unless LibGarnetDir.close(dir) == 0
  end
end

module Garnet::Web
  lib LibGarnetWeb
    fun malloc = garnet_web_malloc(size : LibC::SizeT) : Void*
    fun malloc_large = garnet_web_malloc_large(size : LibC::SizeT) : Void*
    fun crystal_kind = garnet_web_crystal_kind : Int32
    fun element_descriptor = garnet_web_element_descriptor(type_id : Int32) : LibC::SizeT
    fun element_begin = garnet_web_element_begin(type_id : Int32, element_size : Int32)
    fun element_pointers = garnet_web_element_pointers(type_id : Int32, offset : Int32, length : Int32)
    fun element_end = garnet_web_element_end(type_id : Int32)
    fun typed_calloc = garnet_web_typed_calloc(count : LibC::SizeT, element_size : LibC::SizeT, descriptor : LibC::SizeT) : Void*
    fun register_numeric_field = garnet_web_register_numeric_field(type_id : Int32, instance_size : Int32, offset : Int32, length : Int32)
    # Starts the browser's frame loop and never returns: Emscripten leaves
    # through a JavaScript exception, so `ensure` blocks around it do not run.
    fun run = garnet_web_run : NoReturn
    fun collections = garnet_web_collections : LibC::SizeT
  end

  @@frame : Proc(Nil)?

  # Calls *block* once per browser animation frame, forever. Never returns, so
  # whatever the game needs must stay reachable from the block.
  #
  # ```
  # Garnet::Web.run { game.frame }
  # ```
  def self.run(&block : ->) : NoReturn
    @@frame = block
    LibGarnetWeb.run
  end

  # Tells runtime.c which instance variables of each concrete class can never
  # hold a pointer, so the collector skips them (see runtime.c).
  def self.register_layouts : Nil
    {% begin %}
      {% for type in Reference.all_subclasses %}
        {% unless type.type_vars.size > 0 || type.private? || type.abstract? %}
          {% for ivar in type.instance_vars %}
            {% unless ivar.type.has_inner_pointers? %}
              LibGarnetWeb.register_numeric_field({{ type }}.crystal_instance_type_id, instance_sizeof({{ type }}),
                offsetof({{ type }}, @{{ ivar.name.id }}), sizeof(typeof(Pointer({{ type }}).null.value.@{{ ivar.name.id }})))
            {% end %}
          {% end %}
        {% end %}
      {% end %}
    {% end %}
  end

  # :nodoc:
  def self.typed_buffer(type : T.class, count : UInt64) : Pointer(T) forall T
    # Large buffers trade per-word precision for honouring only pointers into
    # their first block, which bdwgc's typed arrays cannot do; a buffer that
    # size is a big target for stray numbers anywhere inside it.
    bytes = count * sizeof(T)
    return LibGarnetWeb.malloc_large(LibC::SizeT.new(bytes)).as(Pointer(T)) if bytes >= ::GC::LARGE_BYTES
    id = T.crystal_instance_type_id
    descriptor = LibGarnetWeb.element_descriptor(id)
    if descriptor == 0
      LibGarnetWeb.element_begin(id, sizeof(T))
      {% begin %}
        {% for ivar in T.instance_vars %}
          {% if ivar.type.has_inner_pointers? %}
            LibGarnetWeb.element_pointers(id, offsetof(T, @{{ ivar.name.id }}), sizeof(typeof(Pointer(T).null.value.@{{ ivar.name.id }})))
          {% end %}
        {% end %}
      {% end %}
      LibGarnetWeb.element_end(id)
      descriptor = LibGarnetWeb.element_descriptor(id)
    end
    LibGarnetWeb.typed_calloc(LibC::SizeT.new(count), LibC::SizeT.new(sizeof(T)), descriptor).as(Pointer(T))
  end

  # :nodoc:
  def self.frame : Nil
    @@frame.try &.call
  end
end

Garnet::Web.register_layouts

# Called by runtime.c once per animation frame.
fun garnet_web_frame : Nil
  Garnet::Web.frame
end
