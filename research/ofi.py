"""ofi.py — Order Flow Imbalance study on FastBook's own replay output.

Reads L2 snapshots (research/snapshots.csv, written by
scripts/replay_synthetic.cpp — see that file's header for exactly why
synthetic data is what's used here, not real market data) and computes
the Cont, Kukanov & Stoikov (2014) order flow imbalance measure:

    e_n = 1[P^b_n >= P^b_{n-1}]*q^b_n  - 1[P^b_n <= P^b_{n-1}]*q^b_{n-1}
        - 1[P^a_n <= P^a_{n-1}]*q^a_n  + 1[P^a_n >= P^a_{n-1}]*q^a_{n-1}

    OFI over an interval = sum of e_n over that interval

Then regresses mid-price change on OFI two ways:
  - CONTEMPORANEOUS: Δmid_t on OFI_t (same interval)
  - PREDICTIVE:       Δmid_{t+1} on OFI_t (next interval, i.e. does
                       today's order flow forecast tomorrow's move)

with Newey-West (HAC) standard errors, because returns are
autocorrelated and plain OLS SEs understate that.

THE POINT OF THIS FILE (see SPEC.md §7 and docs/RESULTS.md): a HIGH
contemporaneous R² is expected and is NOT a trading signal — it is a
description of how price forms (OFI mechanically IS the pressure that
moves the touch). A LOW predictive R² is the honest, useful finding.
Reporting only the contemporaneous number and calling it "alpha" is
exactly the mistake this file exists to avoid.
"""
from __future__ import annotations

import sys
import numpy as np
import pandas as pd
import statsmodels.api as sm


def compute_ofi(df: pd.DataFrame) -> pd.DataFrame:
    """Per-event OFI contribution e_n, vectorised over consecutive rows."""
    pb, qb = df["best_bid"].to_numpy(dtype=np.float64), df["bid_qty"].to_numpy(dtype=np.float64)
    pa, qa = df["best_ask"].to_numpy(dtype=np.float64), df["ask_qty"].to_numpy(dtype=np.float64)

    pb_prev, qb_prev = pb[:-1], qb[:-1]
    pb_cur, qb_cur = pb[1:], qb[1:]
    pa_prev, qa_prev = pa[:-1], qa[:-1]
    pa_cur, qa_cur = pa[1:], qa[1:]

    bid_term = np.where(pb_cur >= pb_prev, qb_cur, 0.0) - np.where(pb_cur <= pb_prev, qb_prev, 0.0)
    ask_term = -np.where(pa_cur <= pa_prev, qa_cur, 0.0) + np.where(pa_cur >= pa_prev, qa_prev, 0.0)
    e = bid_term + ask_term

    out = df.iloc[1:].copy()
    out["e"] = e
    out["mid"] = (out["best_bid"] + out["best_ask"]) / 2.0
    return out


def bucket(df: pd.DataFrame, k: int) -> pd.DataFrame:
    """Aggregate into fixed-size event buckets (a stand-in for fixed time
    intervals — this replay's `ts` is an event counter, not a wall clock;
    see docs/RESULTS.md for why and what real timestamps would need).
    Each bucket's OFI is the sum of e_n within it; Δmid is the mid-price
    change from the bucket's first to its last snapshot."""
    df = df.copy()
    df["bucket"] = df["ts"] // k
    g = df.groupby("bucket")
    agg = g.agg(ofi=("e", "sum"), mid_first=("mid", "first"), mid_last=("mid", "last"), n=("e", "size"))
    agg = agg[agg["n"] >= max(1, k // 2)]  # drop partial trailing bucket
    agg["dmid"] = agg["mid_last"] - agg["mid_first"]
    return agg.reset_index(drop=True)


def hac_regression(y: np.ndarray, x: np.ndarray, maxlags: int) -> dict:
    X = sm.add_constant(x)
    model = sm.OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": maxlags})
    return {
        "beta": model.params[1],
        "beta_se": model.bse[1],
        "t_stat": model.tvalues[1],
        "r2": model.rsquared,
        "n": int(model.nobs),
    }


def run_for_bucket_size(df_e: pd.DataFrame, k: int, split: float = 0.7) -> None:
    b = bucket(df_e, k)
    n = len(b)
    if n < 20:
        print(f"  [k={k}] too few buckets ({n}), skipping")
        return

    maxlags = max(1, int(n ** 0.25))  # common HAC lag rule of thumb

    # Contemporaneous, full sample.
    contemp = hac_regression(b["dmid"].to_numpy(), b["ofi"].to_numpy(), maxlags)

    # Predictive: OFI_t vs dmid_{t+1}, in-sample (all data) and
    # out-of-sample (fit on first `split` fraction, evaluate R^2 on the
    # rest using the in-sample beta — this is the check SPEC.md §7 asks
    # for: "does the relationship hold out of sample").
    ofi_t = b["ofi"].to_numpy()[:-1]
    dmid_t1 = b["dmid"].to_numpy()[1:]
    pred_full = hac_regression(dmid_t1, ofi_t, maxlags)

    split_idx = int(len(ofi_t) * split)
    X_train = sm.add_constant(ofi_t[:split_idx])
    y_train = dmid_t1[:split_idx]
    train_model = sm.OLS(y_train, X_train).fit(cov_type="HAC", cov_kwds={"maxlags": max(1, maxlags // 2)})
    X_test = sm.add_constant(ofi_t[split_idx:])
    y_test = dmid_t1[split_idx:]
    y_pred = train_model.predict(X_test)
    ss_res = float(np.sum((y_test - y_pred) ** 2))
    ss_tot = float(np.sum((y_test - y_test.mean()) ** 2))
    oos_r2 = 1 - ss_res / ss_tot if ss_tot > 0 else float("nan")

    print(f"  [k={k} events/bucket, n_buckets={n}, HAC lags={maxlags}]")
    print(f"    contemporaneous: R^2={contemp['r2']:.4f}  beta={contemp['beta']:.4f}  "
          f"NW-SE={contemp['beta_se']:.4f}  t={contemp['t_stat']:.2f}")
    print(f"    predictive (in-sample):     R^2={pred_full['r2']:.4f}  beta={pred_full['beta']:.4f}  "
          f"NW-SE={pred_full['beta_se']:.4f}  t={pred_full['t_stat']:.2f}")
    print(f"    predictive (out-of-sample): R^2={oos_r2:.4f}  (fit on first {split:.0%}, "
          f"evaluated on last {1-split:.0%})")


def main():
    # Windows' default console codepage mangles the em-dashes used in the
    # docstrings/comments above if they leak into print() output; force
    # UTF-8 so output is identical whether run in a terminal or redirected
    # to a file (docs/RESULTS.md was generated by redirecting this).
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")

    path = sys.argv[1] if len(sys.argv) > 1 else "snapshots.csv"
    df = pd.read_csv(path)
    df = df[(df["best_bid"] > -9_000_000_000) & (df["best_ask"] > -9_000_000_000)]  # drop empty-book rows
    df_e = compute_ofi(df)

    print(f"Loaded {len(df)} snapshots ({len(df_e)} usable consecutive pairs) from {path}\n")
    print("OFI vs mid-price-change regression, at multiple bucket granularities")
    print("(bucket size in EVENTS here — see run_for_bucket_size docstring):\n")

    for k in (10, 50, 200):
        run_for_bucket_size(df_e, k)
        print()

    print("Interpretation (see docs/RESULTS.md for the full discussion):")
    print("  contemporaneous R^2 describes how price forms FROM order flow —")
    print("  it is mechanically high because OFI measures the very pressure")
    print("  that moved the quotes. It is NOT evidence of a trading signal.")
    print("  predictive R^2 (does past OFI forecast the NEXT interval's move)")
    print("  is the number that would matter for trading, and is expected to")
    print("  be much smaller — that gap is the actual finding of this study.")


if __name__ == "__main__":
    main()
