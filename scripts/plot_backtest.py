#!/usr/bin/env python3
"""Charts for an etf_backtest run.

Usage: python3 scripts/plot_backtest.py [backtest_out] [output_dir]
"""
import glob
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

src = Path(sys.argv[1] if len(sys.argv) > 1 else "backtest_out")
dst = Path(sys.argv[2] if len(sys.argv) > 2 else src)
dst.mkdir(parents=True, exist_ok=True)
plt.rcParams.update({"figure.dpi": 130, "axes.grid": True, "grid.alpha": 0.3, "font.size": 9})

series = pd.read_csv(src / "series.csv")
clock = series["t"] / 3600
fills = {Path(p).stem.replace("fills_", ""): pd.read_csv(p) for p in sorted(glob.glob(str(src / "fills_*.csv")))}
order = [c.replace("pnl_", "") for c in series.columns if c.startswith("pnl_")]

# 1. Cumulative PnL per strategy
fig, ax = plt.subplots(figsize=(8, 3.8))
for name in order:
    ax.plot(clock, series[f"pnl_{name}"], label=name, lw=1)
ax.set_xlabel("time of day (h)")
ax.set_ylabel("PnL $ (marked to mid)")
ax.set_title("QQQ market making on real NASDAQ data: cumulative PnL")
ax.legend(ncol=3, fontsize=8)
fig.tight_layout()
fig.savefig(dst / "backtest_pnl.png")

# 2. Markout curves
mid = series.set_index("t")["mid"]
t_lo, t_hi = int(series["t"].min()), int(series["t"].max())
horizons = np.arange(0, 31)
fig, ax = plt.subplots(figsize=(6.5, 3.8))
for name in order:
    f = fills.get(name)
    if f is None or f.empty:
        continue
    sign = np.where(f["side"] == "B", 1.0, -1.0)
    curve = []
    for h in horizons:
        if h == 0:
            ref = f["mid"].to_numpy()
        else:
            idx = np.clip(np.floor(f["t"].to_numpy() + h).astype(int), t_lo, t_hi)
            ref = mid.reindex(idx).to_numpy()
        curve.append(100 * np.nansum(sign * (ref - f["price"].to_numpy()) * f["qty"]) / f["qty"].sum())
    ax.plot(horizons, curve, label=name, marker="o", ms=2)
ax.axhline(0, color="black", lw=0.8)
ax.set_xlabel("seconds after fill")
ax.set_ylabel("markout (cents/share)")
ax.set_title("Adverse selection: value of a fill over time")
ax.legend(fontsize=8)
fig.tight_layout()
fig.savefig(dst / "backtest_markouts.png")

# 3. Where in the spread do passive fills happen, with and without quote pulling?
pairs = [(n, fills[n]) for n in ("naive", "naive_pull") if n in fills and not fills[n].empty]
if pairs:
    fig, ax = plt.subplots(figsize=(6.5, 3.6))
    bins = np.array([-1.0, -0.5, 0.0, 0.5, 1.0])
    width = 0.8 / len(pairs)
    for k, (name, f) in enumerate(pairs):
        edge = np.round(np.where(f["side"] == "B", f["mid"] - f["price"], f["price"] - f["mid"]) * 100, 1)
        share = [100 * np.mean(edge == b) for b in bins]
        ax.bar(np.arange(len(bins)) + (k - (len(pairs) - 1) / 2) * width, share, width, label=name)
    ax.set_xticks(np.arange(len(bins)), [f"{b:+.1f}" for b in bins])
    ax.set_xlabel("mid just before the fill minus our price (cents)")
    ax.set_ylabel("% of fills")
    ax.set_title("Last in line: most naive fills capture no spread")
    ax.legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(dst / "backtest_edge_at_fill.png")

# 4. Ten minutes of QQQ mid vs basket fair value
w = series.iloc[len(series) // 2 : len(series) // 2 + 600]  # mid-session
fig, ax = plt.subplots(figsize=(8, 3.4))
ax.plot(w["t"] / 3600, w["mid"], label="QQQ mid", lw=1, color="black")
ax.plot(w["t"] / 3600, w["fv"], label="fair value (basket + imbalance)", lw=1, color="tab:orange", alpha=0.8)
ax.set_xlabel("time of day (h)")
ax.set_ylabel("$")
ax.set_title("QQQ vs fair value from its holdings (10 minutes)")
ax.legend(fontsize=8)
fig.tight_layout()
fig.savefig(dst / "backtest_fair_value.png")

print(f"wrote charts to {dst}")
