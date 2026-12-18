"""Performance numbers for a backtest, from a list of P&L values over time.

Kept to plain Python so every formula is easy to check by hand.
"""

from __future__ import annotations

import statistics


def max_drawdown(pnl_series: list[float]) -> float:
    """The largest drop from a running peak, as a positive number.

    Example: P&L goes 0, 10, 4, 12, 6 -> the worst fall is 12 -> 6, so 6.
    """
    peak = 0.0  # P&L starts at zero before the first step
    worst = 0.0
    for value in pnl_series:
        peak = max(peak, value)
        worst = max(worst, peak - value)
    return worst


def block_pnl(pnl_series: list[float], block: int) -> list[float]:
    """Splits the run into blocks of `block` steps and returns the P&L made in each."""
    changes = []
    previous = 0.0
    for end in range(block, len(pnl_series) + 1, block):
        changes.append(pnl_series[end - 1] - previous)
        previous = pnl_series[end - 1]
    return changes


def sharpe(pnl_series: list[float], block: int = 1000) -> float:
    """Sharpe ratio per block: mean block P&L divided by its standard deviation.

    A higher number means steadier profit. It is NOT annualised, because the
    simulator has no calendar time. To compare with an annual Sharpe you would
    multiply by sqrt(blocks per year).
    """
    blocks = block_pnl(pnl_series, block)
    if len(blocks) < 2:
        return 0.0
    spread = statistics.stdev(blocks)
    return statistics.mean(blocks) / spread if spread > 0 else 0.0

