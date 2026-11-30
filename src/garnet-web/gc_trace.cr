# Diagnostic builds only (GARNET_WEB_GC_TRACE=1 or GARNET_WEB_GC_DEBUG=1): maps
# Crystal type ids to names for runtime.c's retention tracer.

private def garnet_web_each_type(&)
  {% begin %}
    {% types = Reference.all_subclasses.reject { |t| t.type_vars.size > 0 || t.private? } %}
    {% for t in types %}
      yield {{ t }}.crystal_instance_type_id, {{ t.stringify }}
    {% end %}
    # Common generic instances worth tracing, when the program has them.
    {% if @top_level.has_constant?(:Garnet) && Garnet.has_constant?(:Graphics) && Garnet::Graphics.has_constant?(:Stream) %}
      yield Garnet::Graphics::Stream(Float32).crystal_instance_type_id, "Garnet::Graphics::Stream(Float32)"
      yield Garnet::Graphics::Stream(UInt32).crystal_instance_type_id, "Garnet::Graphics::Stream(UInt32)"
    {% end %}
  {% end %}
end

# Returns the type id of the class named *name*, or -1.
fun garnet_web_find_type(name : UInt8*) : Int32
  wanted = String.new(name)
  garnet_web_each_type { |id, type| return id if type == wanted }
  -1
end

# Writes the name of type *id* into *buffer* (NUL-terminated), or "?".
fun garnet_web_type_name(id : Int32, buffer : UInt8*, size : Int32) : Nil
  found = "?"
  garnet_web_each_type { |type_id, type| found = type if type_id == id }
  bytes = found.to_slice
  count = {bytes.size, size - 1}.min
  buffer.copy_from(bytes.to_unsafe, count)
  buffer[count] = 0_u8
end

# Allocation histogram by power-of-two size; runtime.c keeps the counters
# (Crystal class variables would allocate while counting allocations).
lib LibGarnetWebTrace
  fun note_allocation = garnet_web_note_allocation(size : LibC::SizeT, atomic : Int32)
end

module GC
  def self.realloc(pointer : Void*, size : LibC::SizeT) : Void*
    old_size = LibC::SizeT.new(0)
    LibGC.get_kind_and_size(pointer, pointerof(old_size)) unless pointer.null?
    LibGarnetWebTrace.note_allocation(size, 2) if size > old_size
    previous_def
  end

  def self.malloc(size : LibC::SizeT) : Void*
    LibGarnetWebTrace.note_allocation(size, 0)
    Garnet::Web::LibGarnetWeb.malloc(size)
  end

  def self.malloc_atomic(size : LibC::SizeT) : Void*
    LibGarnetWebTrace.note_allocation(size, 1)
    previous_def
  end
end
