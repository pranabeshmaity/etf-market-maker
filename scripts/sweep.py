#!/usr/bin/env python3
"""Robustness sweeps for etf_backtest.

  python3 scripts/sweep.py latency qqq_day.itch           # order latency 20 us ... 2 ms, plus a no-cross-fill run
  python3 scripts/sweep.py days qqq_0730.itch qqq_1030.itch qqq_1230.itch   # the same strategies on several days

Each run writes its summary.csv under sweep_out/; the combined table goes to
docs/sweep_<mode>.csv and the chart to docs/backtest_<mode>.png.
"""
import subprocess
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd

BIN = "./build/etf_backtest"
SHOW = ["naive", "combined", "naive_pull", "comb_pull"]
LATENCIES_US = [20, 50, 100, 200, 500, 1000, 2000]
plt.rcParams.update({"figure.dpi": 130, "axes.grid": True, "grid.alpha": 0.3, "font.size": 9})


def run(itch, tag, *extra):
    out = Path("sweep_out") / tag
    out.mkdir(parents=True, exist_ok=True)
    cmd = [BIN, str(itch), "--test", "10:00-15:55", "--out", str(out), *map(str, extra)]
    print(" ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    df = pd.read_csv(out / "summary.csv")
    df["run"] = tag
    return df


def latency(itch, docs):
    df = pd.concat([run(itch, f"lat{l}", "--latency-us", l) for l in LATENCIES_US])
    cautious = run(itch, "nocross", "--cross-fill", 0)
    pd.concat([df, cautious]).to_csv(docs / "sweep_latency.csv", index=False)

    fig, (a, b) = plt.subplots(1, 2, figsize=(10, 3.8))
    for name in SHOW:
        d = df[df.strategy == name].sort_values("latency_us")
        a.plot(d.latency_us, d.markout_1s_c, marker="o", ms=3, label=name)
        b.plot(d.latency_us, d.alone_pct, marker="o", ms=3, label=name)
    a.axhline(0, color="black", lw=0.8)
    for ax in (a, b):
        ax.set_xscale("log")
        ax.set_xlabel("order entry / cancel latency (µs)")
    a.set_ylabel("1-second markout (cents/share)")
    a.set_title("Speed is the edge: value of a fill vs latency")
    b.set_ylabel("% of fills where we were the last order left")
    b.set_title("Slower = more often left behind when a level flips")
    a.legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(docs / "backtest_latency.png")

    cols = ["strategy", "fills", "edge_c", "markout_1s_c", "markout_5s_c", "markout_30s_c", "alone_pct"]
    print("\nlatency sweep (1-second markout, cents/share):")
    print(df.pivot(index="strategy", columns="latency_us", values="markout_1s_c").loc[SHOW].round(3).to_string())
    print("\nno crossing fills at all (pessimistic fill model), 200 us:")
    print(cautious[cols].round(3).to_string(index=False))


def days(files, docs):
    df = pd.concat([run(f, Path(f).stem) for f in files])
    df.to_csv(docs / "sweep_days.csv", index=False)

    runs = list(dict.fromkeys(df.run))
    fig, ax = plt.subplots(figsize=(8, 3.8))
    width = 0.8 / len(SHOW)
    for k, name in enumerate(SHOW):
        vals = [df[(df.run == r) & (df.strategy == name)].markout_1s_c.iloc[0] for r in runs]
        ax.bar([i + (k - (len(SHOW) - 1) / 2) * width for i in range(len(runs))], vals, width, label=name)
    ax.axhline(0, color="black", lw=0.8)
    ax.set_xticks(range(len(runs)), runs)
    ax.set_ylabel("1-second markout (cents/share)")
    ax.set_title("Same strategies, different trading days")
    ax.legend(fontsize=8, ncol=4)
    fig.tight_layout()
    fig.savefig(docs / "backtest_days.png")

    print("\n1-second markout by day (cents/share):")
    print(df.pivot(index="strategy", columns="run", values="markout_1s_c").loc[SHOW].round(3).to_string())
    print("\nout-of-sample R^2 of the basket model by day:")
    print(df.groupby("run").oos_r2.first().round(3).to_string())


if __name__ == "__main__":
    if len(sys.argv) < 3 or sys.argv[1] not in ("latency", "days"):
        sys.exit(__doc__)
    docs = Path("docs")
    docs.mkdir(exist_ok=True)
    if sys.argv[1] == "latency":
        latency(sys.argv[2], docs)
    else:
        days(sys.argv[2:], docs)
    print(f"\nwrote {docs}/sweep_{sys.argv[1]}.csv and {docs}/backtest_{sys.argv[1]}.png")
