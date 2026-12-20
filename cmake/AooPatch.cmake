# SPDX-License-Identifier: GPL-3.0-or-later
# One-line fix to the pinned AOO (SonoBus 35f1062 deps/aoo), Stage 4.5.5d.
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
