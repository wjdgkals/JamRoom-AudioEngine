# SPDX-License-Identifier: GPL-3.0-or-later
# Changes to the pinned AOO (SonoBus 35f1062 deps/aoo).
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
# BL-001, sink.cpp: received blocks wait in the block queue while the audio
# queue is full and were moved on only when another datagram arrived. When
# arrivals paused, the audio queue ran dry with complete blocks still waiting
# (2 of 4 blocks with 128 frames and 5 ms), and the underrun recovery then
# threw them away. source_desc::process() now moves them itself when it needs
# more samples and its audio queue is empty, i.e. only where it would have
# underrun. The engine calls
# process() and handle_message() on one thread (the RX worker); AOO used with a
# separate network thread would need a lock around the block queue.
#
# APR-002 work, sink.cpp: process() decided with the old resampling ratio that
# the resampler held enough samples, then applied the new ratio; when that made
# them one short, it reported an underrun with whole blocks still queued (seen
# every ~0.36 s for a second after an outage, while the ratio settles). It
# takes the next block in that case if the caller switched this on for its
# thread (jamroom_aoo_ratio_refill, off by default). Not for every stream: the
# false underrun at a stream's start also discards one surplus block, and
# without it the steady delay at 256 frames is 5.3 ms longer. BL-012 B3b: the
# engine option trimStart uses it too, for streams that have been out; BL-027:
# steadyRefill, for streams that are playing. The switch returns whether a
# block was taken this way since its last call.
#
# BL-012 B3, sink.cpp: the caller may ask process() on its thread to take one
# whole block out of the audio queue without playing it (jamroom_aoo_discard,
# off by default: the engine option trimStart, docs/START_TRIM.md). Only when
# another block is queued behind it, which is cross-faded with the removed one,
# so the signal has no step.
#
# APR-004, sink.cpp: when process() plays nothing, jamroom_aoo_shortage() on its
# thread says why (report only, no effect on the audio): 0 no data was left, 1 a
# playable block was still queued (the false underrun above), 2 blocks were
# queued behind a missing one that may still be resent (packet loss).
#
# BL-029, sink.cpp: with resend on, process_blocks() waits for a lost block as
# long as requests are left, also when it had to be played: the audio queue
# ran dry with later blocks waiting behind it, and the underrun recovery threw
# those away. If the caller switched it on for its thread
# (jamroom_aoo_deadline, off by default: the engine's aooResendLimit = -2),
# process() gives such a block up at the moment it needs it, one block at a
# time: it plays as zeros and counts as lost, like any block AOO gives up. The
# switch returns how many were given up since its last call.
#
# APR-005, sink.cpp: (a) a block played as zeros because it never came is marked
# on its way through the audio queue (see BL-014 below; report only). (b) The
# caller may set hooks for its thread (jamroom_aoo_resend, none by default) that
# are asked before a block is requested again and told when it was. A refused
# request is not counted as an attempt, so the block is still waited for. (c)
# add_packet() counted the blocks it drops in an overrun after clearing the
# queue, i.e. none; they are now reported as lost.
#
# BL-014, sink.cpp: jamroom_aoo_holes() on the thread returns which of those
# blocks process() took since its last call and where in its output each begins
# (report only; it can lie in the middle, because the resampler still holds
# samples of the block before).
#
# BL-013 C2, sink.cpp: jamroom_aoo_attempt() on the thread (off by default)
# makes process() return without playing, and without ending the stream, when it
# has too little for the block: nothing it has read is lost, and the caller may
# ask for the same block again (`again`: the time filter has seen its tag).
# jamroom_aoo_room(): blocks the queue of a source set up on this thread holds
# beyond nbuffers + 8 (default 0). All that came late at once must fit, and
# fewer lost blocks than that keep their place in time: AOO does not empty the
# queue and pad it anew. BL-037: blocks of the listener; of a sender's shorter
# ones as many as last that long (at most 256).
#
# BL-013 C4, sink.cpp: (a) jamroom_aoo_hold() on the thread (off by default)
# makes such an attempt return at a missing block that others wait behind,
# too, instead of giving it up, and says which one it is. (b) JamroomResend::after:
# how many frames of the sender must wait before a missing block is asked for
# (at least one block, at most AOO's own 3; 0: always 3).
#
# BL-015, sink.cpp: the fill ratio above counts whole frames, so that a stereo
# stream is controlled exactly as a mono one.
#
# BL-032, sink.cpp: a format or a packet that cannot be right is ignored. AOO took
# the numbers in them as they came: a channel count of 0 or 20000 ended the
# process, and the place of a part in its block was not checked. Accepted: PCM,
# 1 to 8 channels, blocks of 1 to 4096 frames, 8 to 192 kHz; packets whose
# block has the size of that format, with a rate within a factor of 2 of it.
#
# BL-032, OscReceivedElements.cpp (oscpack): a blob longer than its message was
# accepted: the two checks made an exception but did not throw it. A cut or made-up
# packet had the sink read, and play, the memory behind it; a second blob after
# such a one ended the process. Both now throw, and compare sizes, not pointers.
#
# BL-032, sink.cpp: every new source id a peer names made AOO keep one more source
# for good, each asked for sound at every tick. At most jamroomSourcesMax per sink.
#
# BL-032, sink.cpp: a jump right after block 0 was not seen as a gap (newest_ > 0),
# and every block between was written down as missing: with a far one, seconds of
# work and all of the memory. Now it is a gap like any other. The first block
# after a format still comes with a recovery, which does the same as a gap.
#
# BL-032, source.cpp: a datagram can ask for hundreds of blocks again, and all were
# sent at once, ahead of the next block for everybody. The caller may say how many
# more parts it answers on its thread (jamroom_aoo_requests, none by default: all).
#
# BL-057, source.cpp: what was sent is kept to be sent again on request, also once
# the permission to send it has ended. The caller may have it dropped
# (jamroom_aoo_forget). An empty place of that store was found as block -1.
#
# BL-032, sink.cpp: the format of a stream was asked for once. With that question or
# its answer lost, the sender was never heard. Now it is asked for until it is there.
# And a format that came again emptied the buffers of the stream that was playing:
# with the same number (salt) it is the same stream, and nothing is done. How often a
# source may begin a new one is bounded (src/engine/JamroomFormats.hpp).
#
# BL-016, sink.hpp and sink.cpp: the resampler of a source is
# src/engine/JamroomResampler.hpp: AOO's arithmetic and straight lines, unless the
# thread that sets the source up asked for the better one (jamroom_aoo_sinc, off
# by default). BL-034: it does not read the frame that has not come yet, and the
# channels of blocks of an odd size keep their places.
#
# BL-040, sink.cpp and sink.hpp: with the block queue full of blocks that can be
# played, AOO emptied it, all of them, and padded with zeros. The caller may set
# JamroomResend::surplus: it says how many blocks are queued beyond what the stream
# needs. Those are dropped, oldest first, and what was to come next is cross-faded
# into what comes instead; if there are none, the queue may grow, to twice its size.
# Below 0, or none set: AOO's rule, at the size it had. What counts as a gap of the
# stream is measured with that size, too.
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
    jae_aoo_replace("            if (datarequestqueue_.write_available()){"
                    "            if (jamroomRequests && --*jamroomRequests < 0) break; // JamRoom BL-032\n            if (datarequestqueue_.write_available()){")
    jae_aoo_replace("    if (send_format()){\n        didsomething = true;"
                    "    if (jamroomForget){ // JamRoom BL-057\n        shared_lock lock(update_mutex_);\n        history_.clear();\n        jamroomForget = false;\n    }\n\n    if (send_format()){\n        didsomething = true;")
    jae_aoo_replace("        auto block = history_.find(request.sequence);\n"
                    "        if (request.sequence < 0) continue; // JamRoom BL-057: an emptied place, not a block\n        auto block = history_.find(request.sequence);\n")
    set(text "#include \"JamroomAoo.hpp\"\nstatic thread_local bool jamroomForget = false;\nbool jamroom_aoo_forget(bool on) noexcept { const bool was = jamroomForget; jamroomForget = on; return was; }\nstatic thread_local int* jamroomRequests = nullptr;\nvoid jamroom_aoo_requests(int* left) noexcept { jamroomRequests = left; }\n${text}")
    set(dir "${CMAKE_BINARY_DIR}/aoo_patched")
    file(MAKE_DIRECTORY "${dir}")
    file(WRITE "${dir}/source.cpp.new" "${text}")
    configure_file("${dir}/source.cpp.new" "${dir}/source.cpp" COPYONLY)  # rewritten only when it changes
    set(${out_var} "${dir}/source.cpp" PARENT_SCOPE)
endfunction()

# Replaces text found exactly once in the caller's `text`.
function(jae_aoo_replace from to)
    string(FIND "${text}" "${from}" first)
    string(FIND "${text}" "${from}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text not found exactly once: ${from}")
    endif()
    string(REPLACE "${from}" "${to}" text "${text}")
    set(text "${text}" PARENT_SCOPE)
endfunction()

function(jae_aoo_patched_osc aoo_dir out_var)
    file(READ "${aoo_dir}/deps/oscpack/osc/OscReceivedElements.cpp" text)
    jae_aoo_replace("if( argument + osc::OSC_SIZEOF_INT32 > end )
                                MalformedMessageException("
                    "if( end - argument < (std::ptrdiff_t)osc::OSC_SIZEOF_INT32 ) // JamRoom BL-032
                                throw MalformedMessageException(")
    jae_aoo_replace("argument = argument + osc::OSC_SIZEOF_INT32 + RoundUp4( blobSize );
                            if( argument > end )
                                MalformedMessageException( \"arguments exceed message size\" );"
                    "if( blobSize > (uint32)(end - argument - osc::OSC_SIZEOF_INT32) )
                                throw MalformedMessageException( \"arguments exceed message size\" );
                            argument = argument + osc::OSC_SIZEOF_INT32 + RoundUp4( blobSize );")
    foreach(h OscReceivedElements.h OscHostEndianness.h)
        jae_aoo_replace("#include \"${h}\"" "#include \"osc/${h}\"")
    endforeach()
    set(dir "${CMAKE_BINARY_DIR}/aoo_patched")
    file(WRITE "${dir}/OscReceivedElements.cpp.new" "${text}")
    configure_file("${dir}/OscReceivedElements.cpp.new" "${dir}/OscReceivedElements.cpp" COPYONLY)
    set(${out_var} "${dir}/OscReceivedElements.cpp" PARENT_SCOPE)
endfunction()

function(jae_aoo_patched_sink aoo_dir out_var)
    set(src "${aoo_dir}/lib/src/sink.cpp")
    file(READ "${src}" text)
    set(old "ratio = (audioqueue_.read_available() * audioqueue_.blocksize()) / (float)audioqueue_.capacity();")
    set(new "ratio = ((blockqueue_.size() + audioqueue_.read_available()) * audioqueue_.blocksize() + resampler_.queued() / std::max(1, (int)decoder_->nchannels()) * std::max(1, (int)decoder_->nchannels())) / (float)audioqueue_.capacity();")
    string(FIND "${text}" "${old}" first)
    string(FIND "${text}" "${old}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text not found exactly once in ${src}")
    endif()
    string(REPLACE "${old}" "${new}" text "${text}")
    set(old2 "    while (audioqueue_.read_available() && infoqueue_.read_available()\n")
    set(new2 "    while (readsamples > resampler_.read_available()  // JamRoom BL-001: refill an empty queue\n           && (audioqueue_.read_available() || (process_blocks(), audioqueue_.read_available()) || jamroomGiveUp()) && infoqueue_.read_available()\n")
    string(FIND "${text}" "${old2}" first)
    string(FIND "${text}" "${old2}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text (process loop) not found exactly once in ${src}")
    endif()
    string(REPLACE "${old2}" "${new2}" text "${text}")
    set(old3 "    resampler_.update(samplerate_, s.real_samplerate());\n")
    set(new3 "${old3}    // JamRoom APR-002: the new ratio can make the samples counted above one short
    if (jamroomRatioRefill && resampler_.read_available() < readsamples && resampler_.write_available() >= nsamples
        && (audioqueue_.read_available() || (process_blocks(), audioqueue_.read_available()) || jamroomGiveUp()) && infoqueue_.read_available()){
        block_info info;
        infoqueue_.read(info);
        channel_ = jamroomTake(info.channel, resampler_.read_available() / nchannels, nsamples / nchannels * s.real_samplerate() / info.sr);
        samplerate_ = info.sr;
        resampler_.write(audioqueue_.read_data(), nsamples);
        audioqueue_.read_commit();
        jamroomRefilled = true;
    }
")
    string(FIND "${text}" "${old3}" first)
    string(FIND "${text}" "${old3}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text (resampler update) not found exactly once in ${src}")
    endif()
    string(REPLACE "${old3}" "${new3}" text "${text}")
    set(old4 "    int32_t nsamples = audioqueue_.blocksize();\n\n    // read samples from resampler\n")
    set(new4 "${old4}    // JamRoom BL-029: the block to play now is missing and others wait behind it
    const auto jamroomGiveUp = [this]() -> bool {
        if (!jamroomDeadline || blockqueue_.empty()) return false;
        if (jamroomHold) { jamroomHeld = next_; return false; } // BL-013 C4
        jamroomSkip = true;
        process_blocks();
        jamroomSkip = false;
        return audioqueue_.read_available() > 0;
    };
    // JamRoom BL-012: drop one surplus block, cross-faded into the next
    if (jamroomDiscard && audioqueue_.read_available() >= 2 && infoqueue_.read_available() >= 2){
        auto old = (aoo_sample *)alloca(nsamples * sizeof(aoo_sample));
        std::copy(audioqueue_.read_data(), audioqueue_.read_data() + nsamples, old);
        block_info dropped;
        infoqueue_.read(dropped);
        audioqueue_.read_commit();
        auto next = const_cast<aoo_sample *>(audioqueue_.read_data()); // same thread as every writer
        const int32_t nch = std::max<int32_t>(1, decoder_->nchannels()), nfr = nsamples / nch;
        for (int32_t i = 0; i < nfr * nch; ++i){
            const float g = (float)(i / nch + 1) / (float)nfr;
            next[i] = old[i] + g * (next[i] - old[i]);
        }
        jamroomDiscard = false;
    }
")
    string(FIND "${text}" "${old4}" first)
    string(FIND "${text}" "${old4}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text (process start) not found exactly once in ${src}")
    endif()
    string(REPLACE "${old4}" "${new4}" text "${text}")
    set(old5 "        // buffer ran out -> push \"stop\" event\n")
    set(new5 "${old5}        jamroomShortage = audioqueue_.read_available() ? 1 : blockqueue_.empty() ? 0
            : (blockqueue_.front().sequence == next_ && blockqueue_.front().complete()) ? 1 : 2; // JamRoom APR-004: report only
")
    string(FIND "${text}" "${old5}" first)
    string(FIND "${text}" "${old5}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text (underrun) not found exactly once in ${src}")
    endif()
    string(REPLACE "${old5}" "${new5}" text "${text}")
    set(old6 "        } else if (!ack_list_.get(next).remaining()){\n")
    set(new6 "        } else if (jamroomTakeSkip() || !ack_list_.get(next).remaining()){ // JamRoom BL-029\n")
    string(FIND "${text}" "${old6}" first)
    string(FIND "${text}" "${old6}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "AOO patch: expected text (missing block) not found exactly once in ${src}")
    endif()
    string(REPLACE "${old6}" "${new6}" text "${text}")
    # APR-005: marks and hooks.
    jae_aoo_replace("        channel_ = info.channel;\n        samplerate_ = info.sr;\n\n"
                    "        channel_ = jamroomTake(info.channel, resampler_.read_available() / nchannels, nsamples / nchannels * s.real_samplerate() / info.sr);\n        samplerate_ = info.sr;\n\n")
    jae_aoo_replace("            i.channel = channel_;\n\n            if (b->sequence == next){"
                    "            i.channel = channel_ + jamroomMark; // JamRoom APR-005\n\n            if (b->sequence == next){")
    jae_aoo_replace("                    i.channel = channel_;\n                    infoqueue_.write(i);\n                }\n                // record dropped block\n"
                    "                    i.channel = channel_ + jamroomMark; // JamRoom APR-005\n                    infoqueue_.write(i);\n                }\n                // record dropped block\n")
    jae_aoo_replace("            if (ack.update(s.elapsed_time(), s.resend_interval())){\n                for"
                    "            if (jamroomMayAsk(it->sequence) && ack.update(s.elapsed_time(), s.resend_interval())){ // JamRoom APR-005\n                jamroomAsked(it->sequence);\n                for")
    jae_aoo_replace("                if (ack.update(s.elapsed_time(), s.resend_interval())){\n                    if"
                    "                if (jamroomMayAsk(next + i) && ack.update(s.elapsed_time(), s.resend_interval())){ // JamRoom APR-005\n                    if")
    jae_aoo_replace("resendqueue_.write(data_request { next + i, -1 }); // whole block\n"
                    "resendqueue_.write(data_request { next + i, -1 }); // whole block\n                        jamroomAsked(next + i);\n")
    # BL-014: the zeros that fill the queue after an overrun, a jump or an underrun
    # stand for blocks that never came, too.
    jae_aoo_replace("            i.channel = channel_;\n            infoqueue_.write(i);\n\n            count++;" "            i.channel = channel_ + jamroomMark; // JamRoom BL-014\n            infoqueue_.write(i);\n\n            count++;")
    jae_aoo_replace("                    i.channel = channel_;\n                    infoqueue_.write(i);\n\n                    count++;" "                    i.channel = channel_ + jamroomMark; // JamRoom BL-014\n                    infoqueue_.write(i);\n\n                    count++;")
    # APR-006: so do those a new stream starts with.
    jae_aoo_replace("            // push nominal samplerate + default channel (0)\n            block_info i;\n            i.sr = decoder_->samplerate();\n            i.channel = 0;" "            // push nominal samplerate + default channel (0)\n            block_info i;\n            i.sr = decoder_->samplerate();\n            i.channel = jamroomMark; // JamRoom APR-006")
    # The overrun path counted the queue after emptying it: no loss was reported.
    jae_aoo_replace("                blockqueue_.clear();\n                ack_list_.clear();\n"
                    "                streamstate_.add_lost(blockqueue_.size()); // JamRoom APR-005\n                jamroomFade_ = jamroomWide_ = false; // BL-040\n                blockqueue_.clear();\n                ack_list_.clear();\n")
    jae_aoo_replace("        // clear the block queue and fill audio buffer with zeros.\n        blockqueue_.clear();" "        // clear the block queue and fill audio buffer with zeros.\n        jamroomFade_ = jamroomWide_ = false; // JamRoom BL-040\n        blockqueue_.clear();")
    jae_aoo_replace("        // buffer ran out -> push \"stop\" event\n" "        if (jamroomAttempt) return false; // JamRoom BL-013\n        // buffer ran out -> push \"stop\" event\n")
    jae_aoo_replace("    double error;\n    auto state = timer_.update(t, error);\n    \n   \n    if (state == timer::state::reset){"
                    "    double error;\n    auto state = jamroomAgain ? timer::state::ok : timer_.update(t, error); // JamRoom BL-013\n    if (jamroomAgain) {} else if (state == timer::state::reset){")
    jae_aoo_replace("if (blockqueue_.size() < AOO_BLOCKQUEUE_CHECK_THRESHOLD){" "if (blockqueue_.size() < (jamroomHooks && jamroomHooks->after ? std::max(1, std::min(AOO_BLOCKQUEUE_CHECK_THRESHOLD, jamroomHooks->after / std::max(1, (int)decoder_->blocksize()))) : AOO_BLOCKQUEUE_CHECK_THRESHOLD)){ // JamRoom BL-013 C4")
    # BL-032: what a peer sends is checked before anything is made of it.
    jae_aoo_replace("        LOG_WARNING(\"bad ID for \" << AOO_MSG_FORMAT << \" message\");\n        return 0;\n    }\n"
                    "        LOG_WARNING(\"bad ID for \" << AOO_MSG_FORMAT << \" message\");\n        return 0;\n    }\n    if (!jamroomFormatOk(f, (const char *)settings, size)) return 0; // JamRoom BL-032\n")
    jae_aoo_replace("bool large_gap = newest_ > 0 && diff > blockqueue_.capacity();" "bool large_gap = diff > jamroomCap_; // JamRoom BL-032")
    jae_aoo_replace("    if (!src){\n        // not found - add new source\n"
                    "    if (!src){\n        if (!jamroomRoomForSource(sources_)) return 0; // JamRoom BL-032\n        // not found - add new source\n")
    jae_aoo_replace("    } else {\n        // discard data message, add source and request format!\n"
                    "    } else {\n        if (!jamroomRoomForSource(sources_)) return 0; // JamRoom BL-032\n        // discard data message, add source and request format!\n")
    jae_aoo_replace("    if (!decoder_){\n        LOG_DEBUG(\"ignore data message\");\n"
                    "    if (!decoder_){\n        if (jamroomFormats_.ask(s.elapsed_time())) streamstate_.request_format(); // JamRoom BL-032: until it is there\n        LOG_DEBUG(\"ignore data message\");\n")
    jae_aoo_replace("    unique_lock lock(mutex_);\n\n    salt_ = salt;\n"
                    "    unique_lock lock(mutex_);\n\n    if (decoder_ && salt == salt_) return 1; // JamRoom BL-032: this stream has begun\n    if (!jamroomFormats_.may(s.elapsed_time())) return 0;\n    salt_ = salt;\n")
    jae_aoo_replace("    if (next_ < 0){\n        next_ = d.sequence;" "    if (!jamroomPacketOk(*decoder_, d)) return 0; // JamRoom BL-032\n\n    if (next_ < 0){\n        next_ = d.sequence;")
    jae_aoo_replace("decoder_->samplerate(), s.samplerate(), decoder_->nchannels());" "decoder_->samplerate(), s.samplerate(), decoder_->nchannels(), jamroomSinc); // JamRoom BL-016")
    # BL-040: room beyond what makes AOO empty it.
    jae_aoo_replace("        blockqueue_.resize(nbuffers + 8);" "        jamroomCap_ = nbuffers + 8 + jamroomRoomOf((double)s.blocksize() * decoder_->samplerate() / s.samplerate() / decoder_->blocksize()); // JamRoom BL-013
        blockqueue_.resize(2 * jamroomCap_); // JamRoom BL-040
        jamroomTail_.resize(nsamples);
        jamroomFade_ = jamroomWide_ = false;")
    jae_aoo_replace("        if (blockqueue_.full()){\n" "        // JamRoom BL-040: what is not needed goes, no more
        bool jamroomFits = blockqueue_.size() < jamroomCap_;
        if (!jamroomFits && jamroomHooks && jamroomHooks->surplus){
            float fill;
            get_buffer_fill_ratio(fill);
            int32_t cut = jamroomHooks->surplus(jamroomHooks->data, fill);
            const bool known = cut >= 0;
            while (cut > 0 && blockqueue_.size() > 1 && blockqueue_.front().sequence == next_ && blockqueue_.front().complete()){
                if (!jamroomFade_ && decoder_->decode(blockqueue_.front().data(), blockqueue_.front().size(), jamroomTail_.data(), (int32_t)jamroomTail_.size()) >= 0)
                    jamroomFade_ = true;
                ack_list_.remove(next_++);
                blockqueue_.pop_front();
                streamstate_.add_lost(1);
                jamroomHooks->cut(jamroomHooks->data);
                --cut;
                jamroomFits = true;
            }
            if (known && !blockqueue_.full()) jamroomFits = true; // also if the front is missing: nothing good is dropped for it
            if (jamroomFits && blockqueue_.size() >= jamroomCap_) jamroomWide_ = true;
        }
        if (!jamroomFits){\n")
    jae_aoo_replace("                ack_list_.remove(old);\n                // update 'next'!\n                if (next_ <= old){\n                    next_ = old + 1;\n                }\n                LOG_VERBOSE(\"dropped block"
                    "                ack_list_.remove(old);\n                if (!blockqueue_.full()) blockqueue_.pop_front(); // JamRoom BL-040: insert() does when it is\n                // update 'next'!\n                if (next_ <= old){\n                    next_ = old + 1;\n                }\n                LOG_VERBOSE(\"dropped block")
    # In a queue that has grown such a block would stay in front, and nothing after it be played.
    jae_aoo_replace("        // add new block\n        double srate" "        if (jamroomWide_ && d.sequence < next_) return false; // JamRoom BL-040: its place has just been given up\n        // add new block\n        double srate")
    jae_aoo_replace("            nextneedsfadein_ = -1;\n        }\n        audioqueue_.write_commit();"
                    "            nextneedsfadein_ = -1;\n        }\n        if (jamroomFade_){ // JamRoom BL-040: from what was to come
            const int32_t nch = std::max<int32_t>(1, decoder_->nchannels()), nfr = nsamples / nch;
            for (int32_t i = 0; i < nfr * nch; ++i){
                const float g = (float)(i / nch + 1) / (float)nfr;
                ptr[i] = jamroomTail_[i] + g * (ptr[i] - jamroomTail_[i]);
            }
            jamroomFade_ = false;
        }\n        audioqueue_.write_commit();")
    jae_aoo_replace("    while (!blockqueue_.empty() &&\n           (newest_ - blockqueue_.front().sequence) >= blockqueue_.capacity())"
                    "    if (blockqueue_.empty() || newest_ - blockqueue_.front().sequence < jamroomCap_) jamroomWide_ = false; // JamRoom BL-040
    while (!blockqueue_.empty() &&\n           (newest_ - blockqueue_.front().sequence) >= (jamroomWide_ ? blockqueue_.capacity() : jamroomCap_))")
    # The switches: before the function that uses them, outside any namespace.
    string(PREPEND text "static thread_local bool jamroomSinc = false; // JamRoom BL-016\nvoid jamroom_aoo_sinc(bool on) noexcept { jamroomSinc = on; }\n")
    string(PREPEND text "#include \"JamroomAoo.hpp\"\nstatic constexpr int32_t jamroomMark = 1 << 20; // JamRoom APR-005\nstatic thread_local int jamroomHoles = 0; // BL-014\nstatic thread_local JamroomHole jamroomHole[jamroomHolesMax];\nstatic int32_t jamroomTake(int32_t channel, int32_t at, double frames) noexcept { if (channel < jamroomMark) return channel; if (jamroomHoles < jamroomHolesMax) jamroomHole[jamroomHoles++] = { at, (int32_t)(frames + 0.5) }; return channel - jamroomMark; }\nint jamroom_aoo_holes(const JamroomHole** first) noexcept { const int n = jamroomHoles; *first = jamroomHole; jamroomHoles = 0; return n; }\nstatic thread_local const JamroomResend* jamroomHooks = nullptr;\nvoid jamroom_aoo_resend(const JamroomResend* h) noexcept { jamroomHooks = h; }\nstatic bool jamroomMayAsk(int32_t seq) noexcept { return !jamroomHooks || jamroomHooks->may(jamroomHooks->data, seq); }\nstatic void jamroomAsked(int32_t seq) noexcept { if (jamroomHooks) jamroomHooks->asked(jamroomHooks->data, seq); }\n")
    string(PREPEND text "#include <cstdint>\nstatic thread_local bool jamroomAttempt = false, jamroomAgain = false; // JamRoom BL-013\nvoid jamroom_aoo_attempt(bool on, bool again) noexcept { jamroomAttempt = on; jamroomAgain = again; }\nstatic thread_local bool jamroomHold = false;\nstatic thread_local int32_t jamroomHeld = -1;\nint32_t jamroom_aoo_hold(bool on) noexcept { const int32_t seq = jamroomHeld; jamroomHeld = -1; jamroomHold = on; return seq; }\nstatic thread_local int jamroomRoom = 0;\nvoid jamroom_aoo_room(int blocks) noexcept { jamroomRoom = blocks; }\nstatic int32_t jamroomRoomOf(double each) noexcept { const double n = jamroomRoom * (each > 1 ? each : 1); return n < 256 ? (int32_t)(n + 0.999) : 256; } // BL-037\n")
    jae_aoo_replace("#include \"aoo/aoo_utils.hpp\"\n" "#include \"aoo/aoo_utils.hpp\"\n#include \"JamroomAooCheck.hpp\" // JamRoom BL-032\n")
    string(PREPEND text "static thread_local bool jamroomDiscard = false; // JamRoom BL-012\nbool jamroom_aoo_discard(bool on) noexcept { const bool was = jamroomDiscard; jamroomDiscard = on; return was; }\n")
    string(PREPEND text "static thread_local bool jamroomRatioRefill = false, jamroomRefilled = false; // JamRoom APR-002\nbool jamroom_aoo_ratio_refill(bool on) noexcept { const bool did = jamroomRefilled; jamroomRefilled = false; jamroomRatioRefill = on; return did; }\n")
    string(PREPEND text "static thread_local int jamroomShortage = 0; // JamRoom APR-004\nint jamroom_aoo_shortage() noexcept { return jamroomShortage; }\n")
    string(PREPEND text "static thread_local bool jamroomDeadline = false, jamroomSkip = false; // JamRoom BL-029\nstatic thread_local int jamroomSkipped = 0;\nstatic bool jamroomTakeSkip() noexcept { if (!jamroomSkip) return false; jamroomSkip = false; ++jamroomSkipped; return true; }\nint jamroom_aoo_deadline(bool on) noexcept { const int n = jamroomSkipped; jamroomSkipped = 0; jamroomDeadline = on; return n; }\n")
    set(dir "${CMAKE_BINARY_DIR}/aoo_patched")
    file(MAKE_DIRECTORY "${dir}")
    file(WRITE "${dir}/sink.cpp.new" "${text}")
    configure_file("${dir}/sink.cpp.new" "${dir}/sink.cpp" COPYONLY)
    # Its header, found first beside it; nothing else in AOO includes it.
    file(READ "${aoo_dir}/lib/src/sink.hpp" text)
    jae_aoo_replace("    dynamic_resampler resampler_;" "    jamroom::Resampler resampler_; // JamRoom BL-016")
    jae_aoo_replace("    int32_t protocol_flags_ = 0; // protocol flags sent from the remote source\n"
                    "    int32_t protocol_flags_ = 0; // protocol flags sent from the remote source\n    JamroomFormats jamroomFormats_; // JamRoom BL-032\n    int32_t jamroomCap_ = 0; // JamRoom BL-040\n    std::vector<aoo_sample> jamroomTail_;\n    bool jamroomFade_ = false, jamroomWide_ = false;\n")
    jae_aoo_replace("#include \"common.hpp\"\n" "#include \"common.hpp\"\n#include \"JamroomFormats.hpp\" // JamRoom BL-032\n#include \"JamroomResampler.hpp\" // JamRoom BL-016\n")
    file(WRITE "${dir}/sink.hpp.new" "${text}")
    configure_file("${dir}/sink.hpp.new" "${dir}/sink.hpp" COPYONLY)
    set(${out_var} "${dir}/sink.cpp" PARENT_SCOPE)
endfunction()
