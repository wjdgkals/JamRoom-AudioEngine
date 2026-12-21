# SPDX-License-Identifier: GPL-3.0-or-later
# Two one-line changes to the pinned AOO (SonoBus 35f1062 deps/aoo).
#
# 1. Stage 4.5.5d fix (source.cpp):
#
# source::send_format() allocates its local copy of the sinks to notify with
#   alloca((sinks_.size() + 1) * sizeof(aoo::endpoint))
# but indexes it as aoo::sink_desc*, a larger type under MSVC (32 bytes
# against 24: the Itanium ABI places sink_desc's members in endpoint's tail
# padding, MSVC does not). With five or more sinks flagged for a format
# message at once (adding them, aoo_source_start, setup or a sink's
# codecchange request) it writes past the buffer on Windows and corrupted
# the shared_lock beside it: engine_multi_n8 ended with 0xC0000264 in
# ReleaseSRWLockShared. The fix sizes the buffer by sink_desc, as the other
# three copies of the sink list in the same file already do.
#
# 2. Stage 4.5.5f measurement (sink.cpp, docs/CLOCK_455F.md): the source
# option aoo_opt_buffer_fill_ratio counted whole blocks of the audio queue
# only (0, 0.5, 1 with the 10 ms buffer); it now also counts the blocks
# waiting in the block queue (a backlog; the ratio can exceed 1) and the
# samples in the dynamic resampler, so it follows the queue continuously (1
# sample). The engine's occupancy control reads it on the RX worker; nothing
# else in AOO uses the option.
#
# The fetched tree stays as verified by its manifest; the patched copy of
# source.cpp is written to the build tree and compiled instead. The
# configure fails if the original text is not found exactly once.
function(jae_aoo_patched_source aoo_dir out_var)
    set(src "${aoo_dir}/lib/src/source.cpp")
    file(READ "${src}" text)
    set(bad "(aoo::sink_desc *)alloca((sinks_.size() + 1) * sizeof(aoo::endpoint))")
    set(good "(aoo::sink_desc *)alloca((sinks_.size() + 1) * sizeof(aoo::sink_desc))")
    string(FIND "${text}" "${bad}" first)
    string(FIND "${text}" "${bad}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text not found exactly once in ${src}")
    endif()
    string(REPLACE "${bad}" "${good}" text "${text}")
    set(dir "${CMAKE_BINARY_DIR}/aoo_patched")
    file(MAKE_DIRECTORY "${dir}")
    file(WRITE "${dir}/source.cpp.new" "${text}")
    configure_file("${dir}/source.cpp.new" "${dir}/source.cpp" COPYONLY)  # rewritten only when it changes
    set(${out_var} "${dir}/source.cpp" PARENT_SCOPE)
endfunction()

function(jae_aoo_patched_sink aoo_dir out_var)
    set(src "${aoo_dir}/lib/src/sink.cpp")
    file(READ "${src}" text)
    set(old "ratio = (audioqueue_.read_available() * audioqueue_.blocksize()) / (float)audioqueue_.capacity();")
    set(new "ratio = ((blockqueue_.size() + audioqueue_.read_available()) * audioqueue_.blocksize() + resampler_.read_available()) / (float)audioqueue_.capacity();")
    string(FIND "${text}" "${old}" first)
    string(FIND "${text}" "${old}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text not found exactly once in ${src}")
    endif()
    string(REPLACE "${old}" "${new}" text "${text}")
    set(dir "${CMAKE_BINARY_DIR}/aoo_patched")
    file(MAKE_DIRECTORY "${dir}")
    file(WRITE "${dir}/sink.cpp.new" "${text}")
    configure_file("${dir}/sink.cpp.new" "${dir}/sink.cpp" COPYONLY)
    set(${out_var} "${dir}/sink.cpp" PARENT_SCOPE)
endfunction()
