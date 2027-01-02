// SPDX-License-Identifier: GPL-3.0-or-later
// BL-018: compares programs that carry sound (this engine, SYNCROOM) by what a
// separate recorder took: docs/SYNCROOM_COMPARE_KO.md. No device, no network.
//
//   p2rec signal out=<new .wav> [rate=48000 seconds=150 level_db=-24]
//   p2rec measure way=round|one [max_ms=600] <.wav> [<.wav> ...]
//     way=round  right is the sound back from the peer's cable: half of it is
//                the mean of both directions
//     way=one    right is the peer's own output
//
// The files are numbered in the order given; their names are not printed.
#include "Recording.hpp"

#include <cstdlib>

using namespace jamroom::audio::p2;

static bool number(const std::string& s, double lo, double hi, double& v) {
    char* e = nullptr;
    v = std::strtod(s.c_str(), &e);
    return !s.empty() && !*e && v >= lo && v <= hi;
}
static int usage() {
    std::fprintf(stderr, "usage: p2rec signal out=<new .wav> [rate=48000 seconds=150 level_db=-24]\n"
                         "       p2rec measure way=round|one [max_ms=600] <.wav> [<.wav> ...]\n");
    return 2;
}

int main(int argc, char** argv) {
    const std::string what = argc > 1 ? argv[1] : "";
    std::string out, way;
    std::vector<const char*> files;
    double rate = 48000, seconds = 150, level = -24, farthest = 600;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto eq = a.find('=');
        const auto k = a.substr(0, eq), v = eq == std::string::npos ? "" : a.substr(eq + 1);
        bool ok = true;
        if (what == "signal" && k == "out") out = v;
        else if (what == "signal" && k == "rate") ok = number(v, 44100, 96000, rate);
        else if (what == "signal" && k == "seconds") ok = number(v, 5, 1200, seconds);
        else if (what == "signal" && k == "level_db") ok = number(v, -60, -18, level);
        else if (what == "measure" && k == "way") { way = v; ok = v == "round" || v == "one"; }
        else if (what == "measure" && k == "max_ms") ok = number(v, 10, 3000, farthest);
        else if (what == "measure") files.push_back(argv[i]);
        else ok = false;
        if (!ok) { std::fprintf(stderr, "bad argument %d\n", i); return usage(); }
    }
    if (what == "signal" && !out.empty()) {
        if (std::FILE* old = std::fopen(out.c_str(), "rb")) { std::fclose(old); std::fprintf(stderr, "the file exists already\n"); return 2; }
        std::FILE* f = std::fopen(out.c_str(), "wb");
        if (!f) { std::fprintf(stderr, "the file cannot be written\n"); return 2; }
        bool ok = recording::write(f, unsigned(rate), unsigned(seconds), std::pow(10, level / 20));
        ok &= std::fclose(f) == 0;
        std::printf("REC signal %s seconds=%.0f level_db=%.0f\n", ok ? "written" : "FAILED", seconds, level);
        return ok ? 0 : 2;
    }
    if (what != "measure" || way.empty() || files.empty()) return usage();
    bool all = true;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const unsigned no = unsigned(i + 1);
        recording::Stereo s;
        std::FILE* f = std::fopen(files[i], "rb");
        const char* why = f ? recording::read(f, s) : "cannot be opened";
        if (f) std::fclose(f);
        if (why) { std::printf("REC file=%u error=%s\n", no, why); all = false; continue; }
        const auto r = recording::measure(s, farthest);
        std::printf("REC file=%u seconds=%.1f rate=%.0f found=%u of=%u\n", no, double(s.in.size()) / s.rate, s.rate, r.found, r.tried);
        if (r.inPeak >= 0.99 || r.outPeak >= 0.99) std::printf("REC file=%u hint too loud: a channel is clipped (in_peak=%.2f out_peak=%.2f)\n", no, r.inPeak, r.outPeak);
        if (!r.tried) std::printf("REC file=%u hint nothing goes in on the left channel, or the recording is shorter than max_ms\n", no);
        else if (r.swapped) std::printf("REC file=%u hint the channels are swapped: left has to be the sound that goes in\n", no);
        if (!r.found) { std::printf("REC file=%u delay unknown\n", no); all = false; continue; }
        const double half = way == "round" ? 2 : 1;
        std::printf("REC file=%u delay recorded_ms %s\n", no, r.delay.text().c_str());
        std::printf("REC file=%u delay one_way_ms=%.2f start=%.2f end=%.2f jumps=%u%s\n", no, r.delay.middle() / half, r.firstMs / half, r.lastMs / half, r.jumps,
                    way == "round" ? " (half of the way there and back)" : "");
        if (r.delay.middle() < 2) std::printf("REC file=%u hint too short to be true: this is the sound itself (direct monitoring, or the wrong cable), not what the peer returned\n", no);
        std::printf("REC file=%u sound judged_s=%.1f silences=%u silent_ms=%.0f longest_ms=%.0f per_min=%.2f other_ms=%.0f alike=%.3f\n", no, r.heardMs / 1000, r.silences,
                    r.silentMs, r.longestMs, r.heardMs > 0 ? r.silences * 60000.0 / r.heardMs : 0, r.otherMs, r.alike);
    }
    return all ? 0 : 1;
}
