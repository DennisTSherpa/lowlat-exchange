"""A basic market-making strategy and a backtest that runs it against the
simulator, using the real C++ order book.

The market maker always tries to have one buy order (bid) and one sell order
(ask) in the book, a little below and above the current mid price. It earns
the gap (the "spread") when other traders buy from it and sell to it.

It has two risks:
  * Inventory: if it keeps buying and the price falls, it loses money. To
    limit this, it "skews" its quotes: holding too much makes it quote lower,
    so it is more likely to sell and less likely to buy.
  * Adverse selection: when the price moves before it can update its quotes,
    the trades it gets are the bad ones (it sells just before the price goes
    up). The faster the market moves, the worse this gets.

The backtest also charges the costs a real market maker pays:
  * Fees: every fill pays an exchange fee per share. Orders that rest in the
    book and get hit ("maker") usually pay less than orders that trade
    straight away ("taker").
  * Latency: a decision made at step t only reaches the book at step
    t + latency_steps. Until then the old quotes stay live at stale prices.
  * Queue position: the quotes go into the real C++ book, which fills orders
    at the same price oldest-first, so a new quote waits behind everyone
    already resting at that price.
  * Position limit: checked again when the orders reach the book, so a late
    order can never push the position past max_inventory.

The third table compares two ways of updating quotes: cancel and re-send
both every step (back of the queue each time), or leave a quote alone while
its price is unchanged so it keeps its place in the queue.

The second table fits the parameters on training seeds and reports them on
different (out-of-sample) seeds, next to the default parameters as a baseline.
This is simulated order flow, not real market data.

Run it:
    PYTHONPATH=build/python python3 python/backtest/market_maker.py
"""

from __future__ import annotations

import argparse
import itertools
import math
import os
import statistics
import sys
from collections import deque
from dataclasses import dataclass, field

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "sim"))

import exchange_py as ex  # noqa: E402
from simulator import IdGenerator, MarketSimulator, SimConfig  # noqa: E402

from metrics import max_drawdown, sharpe  # noqa: E402

TICK_DOLLARS = 0.01  # one price tick is one cent


@dataclass
class MarketMakerConfig:
    half_spread: float = 1.0   # quote this many ticks either side of the reference price
    size: int = 5              # quantity per quote
    max_inventory: int = 50    # stop buying (or selling) beyond this position
    skew: float = 0.1          # ticks to shift quotes per unit of inventory (0 = no skew)
    maker_fee: float = 0.0     # dollars per share when our resting order is hit
    taker_fee: float = 0.0     # dollars per share when our order trades on arrival
    # False: cancel and re-send both quotes every step, so they always go to
    # the back of the queue. True: leave a quote alone while its price is
    # unchanged, so it keeps its place in the queue (how real traders quote).
    keep_queue: bool = False


# A quote decision: (bid price or None, ask price or None), in ticks.
Quotes = tuple[int | None, int | None]


@dataclass
class MarketMaker:
    book: ex.OrderBook
    ids: IdGenerator
    config: MarketMakerConfig
    inventory: int = 0         # shares held; negative means short
    cash: int = 0              # in ticks
    fills: int = 0
    volume: int = 0
    max_abs_inventory: int = 0
    # Measurement only (the strategy never uses it to decide anything):
    # for each fill, how far the price was from the true fair price, in our
    # favour. Positive means we bought below fair or sold above it.
    edge_ticks: float = 0.0
    fees: float = 0.0          # dollars paid in exchange fees
    taker_volume: int = 0      # shares that traded as taker (crossed the spread)
    # Our live orders: id -> [side, price, quantity not yet filled].
    _my_orders: dict[int, list] = field(default_factory=dict)
    _last_mid: float | None = None

    def on_trades(self, trades: list[ex.Trade], fair_price: float) -> None:
        """Updates inventory and cash for every trade that involved our orders."""
        for trade in trades:
            for order_id in (trade.maker_id, trade.taker_id):
                order = self._my_orders.get(order_id)
                if order is None:
                    continue
                side = order[0]
                order[2] -= trade.quantity
                if side == ex.Side.Buy:
                    self.inventory += trade.quantity
                    self.cash -= trade.price * trade.quantity
                    self.edge_ticks += (fair_price - trade.price) * trade.quantity
                else:
                    self.inventory -= trade.quantity
                    self.cash += trade.price * trade.quantity
                    self.edge_ticks += (trade.price - fair_price) * trade.quantity
                maker = order_id == trade.maker_id
                fee = self.config.maker_fee if maker else self.config.taker_fee
                self.fees += fee * trade.quantity
                if not maker:
                    self.taker_volume += trade.quantity
                self.fills += 1
                self.volume += trade.quantity
                self.max_abs_inventory = max(self.max_abs_inventory, abs(self.inventory))

    def requote(self, fair_price: float) -> None:
        """Decides new quotes and sends them straight away (no latency)."""
        self.send_quotes(self.decide_quotes(), fair_price)

    def decide_quotes(self) -> Quotes:
        """Works out where to quote from what the book looks like right now.

        The mid price comes from everyone else's orders: our own quotes are
        left out, otherwise the market maker would just be following itself.
        """
        bid, ask = self._best_price_of_others(ex.Side.Buy), self._best_price_of_others(ex.Side.Sell)
        if bid is not None and ask is not None:
            self._last_mid = (bid + ask) / 2
        if self._last_mid is None:
            return (None, None)  # nothing to price off yet

        cfg = self.config
        reference = self._last_mid - cfg.skew * self.inventory
        return (math.floor(reference - cfg.half_spread), math.ceil(reference + cfg.half_spread))

    def _best_price_of_others(self, side: ex.Side) -> int | None:
        for price, quantity in self.book.depth(side, 3):  # we have at most one order per side
            ours = sum(q for s, p, q in self._my_orders.values() if s == side and p == price)
            if quantity > ours:
                return price
        return None

    def send_quotes(self, quotes: Quotes, fair_price: float) -> None:
        """Replaces the old quotes with the new ones in the book.

        The position limit is checked here, when the orders reach the book,
        not when they were decided: with latency the position may have
        changed in between.
        """
        bid_price, ask_price = quotes
        limit = self.config.max_inventory
        wanted = {
            ex.Side.Buy: bid_price if self.inventory < limit else None,
            ex.Side.Sell: ask_price if self.inventory > -limit else None,
        }
        # First cancel every old order we don't keep, then place the new ones,
        # so a new bid can never trade against our own old ask.
        kept = set()
        for order_id, (side, price, _) in list(self._my_orders.items()):
            if self.config.keep_queue and price == wanted[side] and self.book.has_order(order_id):
                kept.add(side)  # same price: keep the order and its place in the queue
                continue
            if self.book.has_order(order_id):
                self.book.cancel(order_id)
            del self._my_orders[order_id]
        for side, price in wanted.items():
            if price is not None and side not in kept:
                self._place(side, price, fair_price)

    def _place(self, side: ex.Side, price: int, fair_price: float) -> None:
        order_id = self.ids.next()
        self._my_orders[order_id] = [side, price, self.config.size]
        # The quote can trade straight away if the market has moved through it.
        self.on_trades(self.book.add_limit(order_id, side, price, self.config.size), fair_price)

    def pnl_ticks(self, mark_price: float) -> float:
        """Profit so far before fees, valuing current inventory at mark_price."""
        return self.cash + self.inventory * mark_price

    def net_pnl_dollars(self, mark_price: float) -> float:
        """Profit after fees, in dollars."""
        return self.pnl_ticks(mark_price) * TICK_DOLLARS - self.fees


@dataclass
class BacktestResult:
    pnl_dollars: float     # net of fees
    fees_dollars: float
    sharpe: float          # per 1,000 steps, see metrics.py
    max_drawdown: float    # dollars
    turnover: float        # dollars traded (both sides added up)
    taker_share: float     # fraction of our volume that crossed the spread
    edge_per_share: float  # average ticks gained (or lost) against fair per share traded
    fills: int
    volume: int
    final_inventory: int
    max_abs_inventory: int
    pnl_series: list[float]


def run_backtest(
    steps: int, sim_config: SimConfig, mm_config: MarketMakerConfig, latency_steps: int = 0
) -> BacktestResult:
    book = ex.OrderBook()
    ids = IdGenerator()
    sim = MarketSimulator(book, ids, sim_config)
    mm = MarketMaker(book, ids, mm_config)

    # Let the providers build up a book before the market maker starts.
    for _ in range(50):
        sim.step()

    # Quote decisions on their way to the book: (step it arrives, quotes).
    in_flight: deque[tuple[int, Quotes]] = deque()
    pnl_series = []
    turnover = 0.0
    for step in range(steps):
        volume_before = mm.volume
        in_flight.append((step + latency_steps, mm.decide_quotes()))
        while in_flight and in_flight[0][0] <= step:
            mm.send_quotes(in_flight.popleft()[1], sim.fair_price)
        trades = sim.step()  # the fair price moves first, then the order flow arrives
        mm.on_trades(trades, sim.fair_price)
        turnover += (mm.volume - volume_before) * sim.fair_price * TICK_DOLLARS
        pnl_series.append(mm.net_pnl_dollars(sim.fair_price))

    return BacktestResult(
        pnl_dollars=pnl_series[-1],
        fees_dollars=mm.fees,
        sharpe=sharpe(pnl_series),
        max_drawdown=max_drawdown(pnl_series),
        turnover=turnover,
        taker_share=mm.taker_volume / mm.volume if mm.volume else 0.0,
        edge_per_share=mm.edge_ticks / mm.volume if mm.volume else 0.0,
        fills=mm.fills,
        volume=mm.volume,
        final_inventory=mm.inventory,
        max_abs_inventory=mm.max_abs_inventory,
        pnl_series=pnl_series,
    )


# Costs used for the "with costs" rows. Typical for US equities: taking
# liquidity costs about $0.003 per share. Many venues pay a rebate to makers,
# but we assume none and charge $0.001 for clearing and regulatory fees, to
# stay on the cautious side.
REALISTIC_FEES = dict(maker_fee=0.001, taker_fee=0.003)
REALISTIC_LATENCY = 2  # steps between deciding on quotes and them reaching the book

TRAIN_SEEDS = range(1, 6)
TEST_SEEDS = range(101, 111)


def average(steps: int, seeds, volatility: float, mm_config: MarketMakerConfig, latency: int) -> dict:
    results = [
        run_backtest(steps, SimConfig(seed=seed, volatility=volatility), mm_config, latency)
        for seed in seeds
    ]
    return {
        "pnl": statistics.mean(r.pnl_dollars for r in results),
        "pnl_sd": statistics.stdev(r.pnl_dollars for r in results) if len(results) > 1 else 0.0,
        "fees": statistics.mean(r.fees_dollars for r in results),
        "sharpe": statistics.mean(r.sharpe for r in results),
        "drawdown": statistics.mean(r.max_drawdown for r in results),
        "fills": statistics.mean(r.fills for r in results),
        "turnover": statistics.mean(r.turnover for r in results),
        "taker": statistics.mean(r.taker_share for r in results),
        "edge": statistics.mean(r.edge_per_share for r in results),
    }


def row(name: str, m: dict) -> str:
    return (
        f"| {name} | {m['pnl']:,.2f} ± {m['pnl_sd']:,.2f} | {m['fees']:,.2f} | {m['sharpe']:.2f} "
        f"| {m['drawdown']:,.2f} | {m['fills']:,.0f} | {m['turnover']:,.0f} | {m['taker']:.0%} |"
    )


HEADER = (
    "| {first} | Net PnL ($) | Fees ($) | Sharpe per 1k steps | Max drawdown ($) | Fills | Turnover ($) | Taker share |\n"
    "|---|---|---|---|---|---|---|---|"
)


def fit(steps: int, volatility: float, keep_queue: bool = False) -> MarketMakerConfig:
    """Picks the half spread and skew with the best average Sharpe on the TRAINING seeds only."""
    best = None
    for half_spread, skew in itertools.product([1, 2, 3, 4], [0.0, 0.05, 0.1, 0.2]):
        config = MarketMakerConfig(half_spread=half_spread, skew=skew, keep_queue=keep_queue, **REALISTIC_FEES)
        score = average(steps, TRAIN_SEEDS, volatility, config, REALISTIC_LATENCY)["sharpe"]
        if best is None or score > best[0]:
            best = (score, config)
    return best[1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--steps", type=int, default=20_000)
    parser.add_argument("--seeds", type=int, default=10, help="number of random seeds to average over")
    args = parser.parse_args()
    seeds = range(1, args.seeds + 1)

    print(f"{args.steps:,} steps per run, average of {args.seeds} seeds (± is the spread across seeds)\n")
    print("Table 1: what costs do to the default market maker (half spread 1, skew 0.1)\n")
    print(HEADER.format(first="Scenario"))
    for market, volatility in [("calm", 0.3), ("fast", 0.6)]:
        for name, fees, latency in [
            ("no costs", {}, 0),
            ("fees", REALISTIC_FEES, 0),
            (f"fees + {REALISTIC_LATENCY}-step latency", REALISTIC_FEES, REALISTIC_LATENCY),
        ]:
            m = average(args.steps, seeds, volatility, MarketMakerConfig(**fees), latency)
            print(row(f"{market} market, {name}", m))

    print(
        f"\nTable 2: parameters fitted on training seeds {TRAIN_SEEDS.start}-{TRAIN_SEEDS.stop - 1}, "
        f"results on unseen seeds {TEST_SEEDS.start}-{TEST_SEEDS.stop - 1} (fees + latency)\n"
    )
    print(HEADER.format(first="Market, strategy"))
    for market, volatility in [("calm", 0.3), ("fast", 0.6)]:
        fitted = fit(args.steps, volatility)
        baseline = MarketMakerConfig(**REALISTIC_FEES)
        for name, config in [
            ("baseline (half spread 1, skew 0.1)", baseline),
            (f"fitted (half spread {fitted.half_spread:g}, skew {fitted.skew:g})", fitted),
        ]:
            m = average(args.steps, TEST_SEEDS, volatility, config, REALISTIC_LATENCY)
            print(row(f"{market}: {name}", m))

    print(
        f"\nTable 3: keeping queue place vs re-sending quotes every step, on unseen seeds "
        f"{TEST_SEEDS.start}-{TEST_SEEDS.stop - 1} (fees + latency; fitted on training seeds only)\n"
    )
    print(HEADER.format(first="Market, strategy"))
    for market, volatility in [("calm", 0.3), ("fast", 0.6)]:
        fitted = fit(args.steps, volatility, keep_queue=True)
        for name, config in [
            ("re-send every step (baseline)", MarketMakerConfig(**REALISTIC_FEES)),
            ("keep queue place", MarketMakerConfig(keep_queue=True, **REALISTIC_FEES)),
            (f"keep queue place, fitted (half spread {fitted.half_spread:g}, skew {fitted.skew:g})", fitted),
        ]:
            m = average(args.steps, TEST_SEEDS, volatility, config, REALISTIC_LATENCY)
            print(row(f"{market}: {name}", m))


if __name__ == "__main__":
    main()
