#!/usr/bin/env python3
"""Plots for an etf_sim run.

Usage: python3 scripts/plot_etf.py [etf_out_dir] [output_dir]
Needs pandas + matplotlib (pip install pandas matplotlib).
"""
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

src = Path(sys.argv[1] if len(sys.argv) > 1 else "etf_out")
dst = Path(sys.argv[2] if len(sys.argv) > 2 else src)
dst.mkdir(parents=True, exist_ok=True)

ts = pd.read_csv(src / "timeseries.csv")
fills = pd.read_csv(src / "fills.csv")
hours = ts["t"] / 3600 + 9.5  # clock time

plt.rcParams.update({"figure.dpi": 130, "axes.grid": True, "grid.alpha": 0.3, "font.size": 9})

# 1. PnL attribution through the day
fig, ax = plt.subplots(figsize=(8, 4))
ax.plot(hours, ts["pnl"], label="total", lw=2, color="black")
ax.plot(hours, ts["edge"], label="spread capture")
ax.plot(hours, ts["inventory"], label="inventory MTM")
ax.plot(hours, ts["fees_net"], label="rebates - taker fees")
ax.plot(hours, -ts["hedge_cost"], label="- hedging cost")
ax.plot(hours, -ts["cr_fees"], label="- create/redeem fees")
ax.set_xlabel("time of day (h)")
ax.set_ylabel("$")
ax.set_title("Market-maker PnL attribution")
ax.legend(ncol=3, fontsize=8)
fig.tight_layout()
fig.savefig(dst / "pnl_attribution.png")

# 2. Positions
fig, ax = plt.subplots(figsize=(8, 3.2))
ax.plot(hours, ts["etf_pos"], label="ETF position", lw=0.8)
ax.plot(hours, ts["hedge_pos"], label="basket hedge", lw=0.8)
ax.plot(hours, ts["etf_pos"] + ts["hedge_pos"], label="net delta", lw=1.2, color="black")
ax.set_xlabel("time of day (h)")
ax.set_ylabel("shares (ETF-equivalent)")
ax.set_title("Inventory: ETF vs basket hedge (steps = create/redeem)")
ax.legend(fontsize=8)
fig.tight_layout()
fig.savefig(dst / "positions.png")

# 3. Markout curves (adverse selection) by counterparty
nav = ts.drop_duplicates("t", keep="last").set_index("t")["nav"]
t_max = int(ts["t"].max())
horizons = np.arange(0, 61, 1)
fig, ax = plt.subplots(figsize=(6, 3.5))
for who, colour in [("noise", "tab:blue"), ("informed", "tab:red")]:
    f = fills[fills["counterparty"] == who]
    if f.empty:
        continue
    sign = np.where(f["side"] == "B", 1.0, -1.0)
    curve = []
    for h in horizons:
        idx = np.minimum(np.ceil(f["t"].to_numpy() + h), t_max).astype(int)
        idx = np.maximum(idx, int(ts["t"].min()))
        fut = nav.reindex(idx).to_numpy()
        curve.append(100 * np.sum(sign * (fut - f["price"].to_numpy()) * f["qty"]) / f["qty"].sum())
    ax.plot(horizons, curve, label=f"vs {who}", color=colour)
ax.axhline(0, color="black", lw=0.8)
ax.set_xlabel("seconds after fill")
ax.set_ylabel("markout (cents/share)")
ax.set_title("Markouts: informed flow turns profitable fills into losses")
ax.legend()
fig.tight_layout()
fig.savefig(dst / "markouts.png")

# 4. Two-minute zoom: NAV, market and MM quotes
mid = len(ts) // 2
z = ts.iloc[mid : mid + 120]
fig, ax = plt.subplots(figsize=(8, 3.5))
ax.plot(z["t"], z["nav"], label="NAV (fair value)", color="black", lw=1.5)
ax.step(z["t"], z["best_bid"].replace(0, np.nan), where="post", label="best bid", color="tab:green", lw=0.8)
ax.step(z["t"], z["best_ask"].replace(0, np.nan), where="post", label="best ask", color="tab:red", lw=0.8)
ax.scatter(z["t"], z["mm_bid"].replace(0, np.nan), s=6, color="tab:green", label="MM bid")
ax.scatter(z["t"], z["mm_ask"].replace(0, np.nan), s=6, color="tab:red", label="MM ask")
ax.set_xlabel("seconds since open")
ax.set_ylabel("$")
ax.set_title("Quotes around NAV (2-minute window)")
ax.legend(ncol=5, fontsize=7)
fig.tight_layout()
fig.savefig(dst / "quotes_zoom.png")

print(f"wrote 4 charts to {dst}")
