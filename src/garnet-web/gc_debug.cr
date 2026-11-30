# Diagnostic build only (build-web with GARNET_WEB_GC_DEBUG=1): routes every
# allocation through bdwgc's debug allocator so it records back pointers, and
# runtime.c can then explain why sampled objects are still alive.
lib LibGC
  fun debug_malloc = GC_debug_malloc(size : SizeT, file : UInt8*, line : Int32) : Void*
  fun debug_malloc_atomic = GC_debug_malloc_atomic(size : SizeT, file : UInt8*, line : Int32) : Void*
  fun debug_malloc_atomic_ignore_off_page = GC_debug_malloc_atomic_ignore_off_page(size : SizeT, file : UInt8*, line : Int32) : Void*
  fun debug_realloc = GC_debug_realloc(ptr : Void*, size : SizeT, file : UInt8*, line : Int32) : Void*
  fun debug_free = GC_debug_free(ptr : Void*)
  fun debug_register_finalizer_ignore_self = GC_debug_register_finalizer_ignore_self(obj : Void*, fn : Finalizer, cd : Void*, ofn : Finalizer*, ocd : Void**)
end

module GC
  def self.malloc(size : LibC::SizeT) : Void*
    LibGC.debug_malloc(size, "".to_unsafe, 0)
  end

  def self.malloc_atomic(size : LibC::SizeT) : Void*
    LibGC.debug_malloc_atomic(size, "".to_unsafe, 0)
  end

  def self.realloc(ptr : Void*, size : LibC::SizeT) : Void*
    LibGC.debug_realloc(ptr, size, "".to_unsafe, 0)
  end

  def self.free(pointer : Void*) : Nil
    LibGC.debug_free(pointer)
  end

  private def self.add_finalizer_impl(object : T) forall T
    LibGC.debug_register_finalizer_ignore_self(object.as(Void*),
      ->(obj, data) { obj.as(T).finalize; nil },
      nil, nil, nil)
    nil
  end
end

