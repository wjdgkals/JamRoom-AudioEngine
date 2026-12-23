# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage 4.5.5h: run the AOO comparison series with aoobench_legacy and
aoobench_official (built with -DJAE_AOO_OFFICIAL=ON) and print text tables.

Usage: python3 tools/aoobench/compare.py <bin-dir> <series> [secs]
  series: sweep-ideal | sweep-lan | sweep-wan | sweep-lan4   minimum stable buffer per dev/net
          stable    minimum stable buffer under seeds, drift, variable callbacks, loss
          fault     recovery at a fixed 10 ms buffer: stall, buffer change, burst loss
          long      600 s: 4 participants, and variable callbacks with drift
          quality   aligned residual for sine, sweep, impulse, drum, music
Every run is deterministic (virtual time): the same binary gives the same table.
"pass" means: every click identified, no corrupt click, no gap and no zero
run (>= 16 samples) in any direction after the 2 s warm-up.
"""
import itertools
import os
import re
import subprocess
import sys

BUFS = [1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 15, 20, 25, 30, 40, 50, 60]
LAN = ["net_ms=1", "jitter_ms=1"]
IMPLS = ["legacy", "official"]
EXE = ".exe" if os.name == "nt" else ""


def run(bindir, impl, args):
    r = subprocess.run([os.path.join(bindir, "aoobench_" + impl + EXE)] + args, capture_output=True, text=True)
    lines = [l for l in r.stdout.splitlines() if l.startswith("result")]
    if not lines:
        return None
    return dict(re.findall(r"(\w+)=(\S+)", lines[0].replace("lat_ms p50", "lat_p50")))


def minbuf(bindir, impl, args):
    for b in BUFS:
        d = run(bindir, impl, args + [f"buf_ms={b}"])
        if d and d.get("verdict") == "pass":
            return b, d
    return None, None


def main():
    bindir, series = sys.argv[1], sys.argv[2]
    secs = sys.argv[3] if len(sys.argv) > 3 else "60"
    if series.startswith("sweep-"):
        scen = series[6:]
        n = "4" if scen == "lan4" else "2"
        extra = {
            "ideal": ["net_ms=0.3", "jitter_ms=0", "ppm=0,0"],
            "lan": LAN + ["ppm=0,30"],
            "lan4": LAN + ["ppm=0,30,-20,10"],
            "wan": ["net_ms=8", "jitter_ms=3", "ppm=0,30", "loss=0.001"],
        }[scen]
        print(f"series={series} n={n} secs={secs} {' '.join(extra)}")
        print("impl dev net minbuf_ms lat_p50 lat_p99 lat_max aoo_p50 resent cpu_us")
        for impl in IMPLS:
            for dev, net in itertools.product([64, 128, 256], [64, 128, 256]):
                b, d = minbuf(bindir, impl, [f"n={n}", f"dev={dev}", f"net={net}", f"secs={secs}"] + extra)
                if b is None:
                    print(impl, dev, net, "none", flush=True)
                else:
                    print(impl, dev, net, b, d["lat_p50"], d["p99"], d["max"], d["aoo_ms_p50"], d["resent"],
                          d["cpu_us_per_callback"], flush=True)
    elif series == "stable":
        cfg = [(64, 64), (128, 128), (64, 128), (256, 256), (128, 64)]
        sc = {
            "seed2": ["seed=2", "ppm=0,30"], "seed3": ["seed=3", "ppm=0,30"], "drift100": ["ppm=0,100"],
            "drift300": ["ppm=-150,150"], "var": ["dev_var=1", "ppm=0,30"], "nodyn_drift30": ["dyn=0", "ppm=0,30"],
            "loss1pct": ["loss=0.01", "ppm=0,30"],
        }
        print(f"series=stable n=2 secs={secs} {' '.join(LAN)}")
        print("scenario impl dev net minbuf_ms lat_p50 lat_p99 lat_max resent")
        for name, a in sc.items():
            for impl in IMPLS:
                for dev, net in cfg:
                    b, d = minbuf(bindir, impl, ["n=2", f"dev={dev}", f"net={net}", f"secs={secs}"] + LAN + a)
                    print(name, impl, dev, net, *([b, d["lat_p50"], d["p99"], d["max"], d["resent"]] if b else ["none"]),
                          flush=True)
    elif series == "fault":
        cfg = [(64, 64), (128, 128), (64, 128), (256, 256)]
        sc = {"stall50": ["stall=1:20:50"], "stall300": ["stall=1:20:300"], "rebuf64": ["rebuf=1:20:64"],
              "rebuf256": ["rebuf=1:20:256"], "burst100": ["burst=20:100"]}
        print(f"series=fault n=2 secs=40 buf_ms=10 ppm=0,30 {' '.join(LAN)}")
        print("scenario impl dev net clicks gap_events max_gap_ms zero_events lat_p50 lat_end lat_max stops")
        for name, a in sc.items():
            for impl in IMPLS:
                for dev, net in cfg:
                    d = run(bindir, impl, ["n=2", f"dev={dev}", f"net={net}", "secs=40", "buf_ms=10", "ppm=0,30"] + LAN + a)
                    print(name, impl, dev, net, d["clicks"], d["gap_events"], d["max_gap_ms"], d["zero_events"],
                          d["lat_p50"], d["lat_end_ms"], d["max"], d["stops"], flush=True)
    elif series == "long":
        print("series=long secs=600 " + " ".join(LAN))
        print("case impl clicks lat_p50 lat_p99 lat_max lat_end gap_events zero_events cpu_us rss_kb verdict")
        cases = [("4p_64_64_b4", ["n=4", "ppm=0,30,-20,10", "dev=64", "net=64", "buf_ms=4"]),
                 ("4p_128_128_b4", ["n=4", "ppm=0,30,-20,10", "dev=128", "net=128", "buf_ms=4"]),
                 ("4p_256_256_b8", ["n=4", "ppm=0,30,-20,10", "dev=256", "net=256", "buf_ms=8"]),
                 ("2p_var128_b10", ["n=2", "ppm=0,30", "dev=128", "net=128", "buf_ms=10", "dev_var=1"]),
                 ("2p_var128_b15", ["n=2", "ppm=0,30", "dev=128", "net=128", "buf_ms=15", "dev_var=1"])]
        for name, a in cases:
            for impl in IMPLS:
                d = run(bindir, impl, a + ["secs=600"] + LAN)
                print(name, impl, d["clicks"], d["lat_p50"], d["p99"], d["max"], d["lat_end_ms"], d["gap_events"],
                      d["zero_events"], d["cpu_us_per_callback"], d["peak_rss_kb"], d["verdict"], flush=True)
    elif series == "quality":
        print(f"series=quality n=2 dev=128 net=128 buf_ms=10 secs={secs} {' '.join(LAN)} (direction 1->0)")
        sigs = [["signal=sine", "freq=1000"], ["signal=sine", "freq=15000"], ["signal=sweep"], ["signal=impulse"],
                ["signal=drum"], ["signal=music"]]
        for sig in sigs:
            for impl, rs in [("legacy", []), ("official", []), ("official", ["resample=1"])]:
                for ppm in ["ppm=0,0", "ppm=0,100"]:
                    r = subprocess.run([os.path.join(bindir, "aoobench_" + impl + EXE), "n=2", "dev=128", "net=128",
                                        "buf_ms=10", f"secs={secs}", ppm] + LAN + sig + rs, capture_output=True, text=True)
                    line = next((l for l in r.stdout.splitlines() if l.startswith("pair 1->0")), "")
                    d = dict(re.findall(r"(\w+)=(\S+)", line.replace("snr_db p50", "snr_p50")))
                    sine = next((l for l in r.stdout.splitlines() if l.startswith("sine 1->0")), "")
                    e = dict(re.findall(r"(\w+)=(\S+)", sine.replace("pitch_ppm mean", "pitch_mean").replace("thdn_db p50", "thdn_p50")))
                    tag = "_".join(x.split("=")[1] for x in sig)
                    if sine:  # the lag-tracked residual is not meaningful for a pure tone (periodic); THD+N and pitch are
                        print(tag, impl, "linear" if rs else "default", ppm[4:], "thdn_p50=" + e["thdn_p50"], "thdn_min=" + e["min"],
                              "pitch_mean=" + e["pitch_mean"], "pitch_sd=" + e["sd"], "expected=" + e["expected"],
                              "gap_events=" + d.get("gap_events", "?"), flush=True)
                    else:
                        print(tag, impl, "linear" if rs else "default", ppm[4:], "snr_p50=" + str(d.get("snr_p50")),
                              "snr_p5=" + str(d.get("p5")), "snr_min=" + str(d.get("min")), "below30=" + str(d.get("below30")),
                              "lag_slope_ppm=" + str(d.get("lag_slope_ppm")), "clock_ppm=" + str(d.get("clock_ppm")),
                              "gap_events=" + str(d.get("gap_events")), flush=True)
    else:
        sys.exit("unknown series")


if __name__ == "__main__":
    main()
