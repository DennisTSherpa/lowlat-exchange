"""Paper trading: run the market maker off the live market-data feed, with
simulated fills only.

The paper trader never sends an order. It listens to the exchange's UDP
feed, keeps its own copy of the book (feed.py), decides quotes the same way
as the backtest's MarketMaker, and keeps *virtual* orders. A virtual order
is filled when the feed shows that a real order would have been:

  * Queue position. A new virtual bid at price P joins the back of the
    queue: everyone already resting at P (the level's total from the feed)
    is ahead of it. A sell trade at P first uses up the quantity ahead of
    us; only what is left fills us. When the level shrinks without a trade
    (someone cancelled), we can't tell who left, so we only lower the
    quantity ahead if it is now bigger than the whole level (the cautious
    choice: assume people behind us cancelled).
  * Trade through. A sell trade at a price below our bid means the seller
    went past our price, so our bid would have been filled first.
  * Crossing order. If a new ask appears at or below our bid, that seller
    would have traded with us instead of resting.
  * Latency. A quote decision made at time t becomes live at t + latency.
    Until then the old virtual orders stay where they were.
  * Taker fills. If a new quote would cross the book when it becomes live,
    it trades straight away against the levels it crosses, paying the taker
    fee. Fills from resting virtual orders pay the maker fee.
  * Position limit, checked when the quote becomes live.

What this cannot model: our virtual orders are not in the real book, so we
have no market impact. Other traders cannot react to our quotes, and a real
order of ours would have taken liquidity that, here, stays in the book for
others. Paper results are therefore usually a little better than live.

Time can be in any unit. The script below drives the simulator itself and
uses its step number as the clock (latency 2 steps, as in the backtest).
With --listen it only listens (someone else sends the order flow) and uses
wall-clock seconds, the way paper trading against a real feed would.

Run it (after building; starts its own exchange_server):
    PYTHONPATH=build/python python3 python/paper/paper_trader.py
"""

from __future__ import annotations

import argparse
import math
import os
import subprocess
import sys
import time
from dataclasses import dataclass, field

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "sim"))
sys.path.insert(0, os.path.join(HERE, "..", "backtest"))

from feed import BUY, SELL, FeedBook, FeedListener, Message  # noqa: E402
from market_maker import REALISTIC_FEES, TICK_DOLLARS, MarketMakerConfig  # noqa: E402
from metrics import max_drawdown, sharpe  # noqa: E402


@dataclass
class VirtualOrder:
    side: int
    price: int
    remaining: int
    ahead: int  # quantity resting in front of us at this price


@dataclass
class PaperMarketMaker:
    config: MarketMakerConfig
    latency: float = 0.0
    # True: leave a quote alone while its price is unchanged, keeping its
    # place in the queue. False: cancel and re-send both quotes every tick
    # (back of the queue each time), like the backtest's MarketMaker with
    # keep_queue=False.
    keep_queue_position: bool = True
    inventory: int = 0
    cash: int = 0              # ticks
    fees: float = 0.0          # dollars
    fills: int = 0
    volume: int = 0
    taker_volume: int = 0
    max_abs_inventory: int = 0
    orders: dict[int, VirtualOrder] = field(default_factory=dict)  # side -> live virtual order
    # Quote decisions on their way: (time they become live, bid, ask).
    pending: list[tuple[float, int | None, int | None]] = field(default_factory=list)
    _decided: tuple[int | None, int | None] = (None, None)

    # --- feed side: called for every message, BEFORE it is applied to the book ---

    def on_message(self, message: Message, book: FeedBook) -> None:
        if message.kind == "T":
            # The aggressor's side: an aggressive sell can fill our bid, and the reverse.
            order = self.orders.get(BUY if message.side == SELL else SELL)
            if order is None:
                return
            better = message.price < order.price if order.side == BUY else message.price > order.price
            if better:  # traded through our price
                self._fill(order, message.quantity, maker=True)
            elif message.price == order.price:
                used = min(order.ahead, message.quantity)
                order.ahead -= used
                self._fill(order, message.quantity - used, maker=True)
            return

        # Level update on our own side and price: the queue ahead can only shrink.
        order = self.orders.get(message.side)
        if order is not None and message.price == order.price:
            order.ahead = min(order.ahead, message.quantity)
        # Level update on the other side that grew at or through our price:
        # a crossing order rested there, so it would have traded with us.
        opposite = self.orders.get(SELL if message.side == BUY else BUY)
        if opposite is not None:
            crosses = message.price <= opposite.price if opposite.side == BUY else message.price >= opposite.price
            added = message.quantity - book.quantity_at(message.side, message.price)
            if crosses and added > 0:
                self._fill(opposite, added, maker=True)

    def _fill(self, order: VirtualOrder, quantity: int, maker: bool, price: int | None = None) -> None:
        quantity = min(quantity, order.remaining)
        if quantity <= 0:
            return
        price = order.price if price is None else price
        order.remaining -= quantity
        if order.side == BUY:
            self.inventory += quantity
            self.cash -= price * quantity
        else:
            self.inventory -= quantity
            self.cash += price * quantity
        self.fees += (self.config.maker_fee if maker else self.config.taker_fee) * quantity
        if not maker:
            self.taker_volume += quantity
        self.fills += 1
        self.volume += quantity
        self.max_abs_inventory = max(self.max_abs_inventory, abs(self.inventory))
        if order.remaining == 0:
            self.orders.pop(order.side, None)

    # --- strategy side: called once per clock tick ---

    def tick(self, now: float, book: FeedBook) -> None:
        """Makes due quote decisions live, then decides new quotes."""
        while self.pending and self.pending[0][0] <= now:
            _, bid, ask = self.pending.pop(0)
            self._go_live(book, bid, ask)
        quotes = self.decide_quotes(book)
        # Only send a change, as a real trader would: new prices, or a quote
        # that was filled and needs replacing.
        filled = not self.pending and any(
            price is not None and side not in self.orders for side, price in ((BUY, quotes[0]), (SELL, quotes[1]))
        )
        if quotes != self._decided or filled or not self.keep_queue_position:
            self._decided = quotes
            if self.latency <= 0:
                self._go_live(book, *quotes)
            else:
                self.pending.append((now + self.latency, *quotes))

    def decide_quotes(self, book: FeedBook) -> tuple[int | None, int | None]:
        mid = book.mid()  # our orders are virtual, so the feed book is everyone else's
        if mid is None:
            return self._decided
        reference = mid - self.config.skew * self.inventory
        return (math.floor(reference - self.config.half_spread), math.ceil(reference + self.config.half_spread))

    def _go_live(self, book: FeedBook, bid: int | None, ask: int | None) -> None:
        limit = self.config.max_inventory
        self._replace(book, BUY, bid if self.inventory < limit else None)
        self._replace(book, SELL, ask if self.inventory > -limit else None)

    def _replace(self, book: FeedBook, side: int, price: int | None) -> None:
        current = self.orders.get(side)
        if current is not None and current.price == price and self.keep_queue_position:
            return  # same price: keep our place in the queue
        self.orders.pop(side, None)
        if price is None:
            return
        order = VirtualOrder(side, price, self.config.size, ahead=book.quantity_at(side, price))
        self.orders[side] = order
        # Crossing the book: trade straight away against the levels we cross, as a taker.
        opposite = SELL if side == BUY else BUY
        for level_price, quantity in book.depth(opposite, 10):
            crosses = level_price <= price if side == BUY else level_price >= price
            if not crosses or side not in self.orders:
                break
            self._fill(order, quantity, maker=False, price=level_price)

    def net_pnl_dollars(self, mark: float) -> float:
        return (self.cash + self.inventory * mark) * TICK_DOLLARS - self.fees


# --- running it ---------------------------------------------------------------


@dataclass
class PaperResult:
    pnl_dollars: float
    fees_dollars: float
    sharpe: float
    max_drawdown: float
    fills: int
    volume: int
    taker_share: float
    final_inventory: int
    packets: int
    missed_messages: int
    seconds: float


def free_tcp_port() -> int:
    import socket

    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def default_server() -> str:
    return os.path.join(HERE, "..", "..", "build", "exchange_server")


def run_paper_session(
    steps: int,
    seed: int,
    volatility: float,
    mm_config: MarketMakerConfig,
    latency_steps: int = 2,
    server: str | None = None,
    shadow=None,
    port: int = 0,
    keep_queue_position: bool = True,
) -> tuple[PaperResult, FeedBook]:
    """Starts exchange_server with a feed, sends simulated order flow to it
    over TCP and paper-trades off the feed. The clock is the step number.
    """
    from order_entry import OrderEntryClient, RemoteBook
    from simulator import IdGenerator, MarketSimulator, SimConfig

    listener = FeedListener()
    if port == 0:
        port = free_tcp_port()
    process = subprocess.Popen(
        [server or default_server(), "--feed", str(listener.port), str(port)],
        stdout=subprocess.DEVNULL,
    )
    book = FeedBook()
    trader = PaperMarketMaker(mm_config, latency=latency_steps, keep_queue_position=keep_queue_position)
    try:
        client = None
        for _ in range(100):  # wait for the server to start listening
            try:
                client = OrderEntryClient(port)
                break
            except ConnectionRefusedError:
                time.sleep(0.05)
        if client is None:
            raise RuntimeError("exchange_server did not start")
        remote = RemoteBook(client, shadow)
        sim = MarketSimulator(remote, IdGenerator(), SimConfig(seed=seed, volatility=volatility))

        def drain() -> None:
            # The single-threaded server sends the feed packet before the
            # TCP response, so after a response its packet is already here.
            for packet in listener.packets():
                for message in book.new_messages(packet):
                    trader.on_message(message, book)
                    book.apply(message)

        start = time.perf_counter()
        for _ in range(50):  # let the providers build a book first, as in the backtest
            sim.step()
        drain()
        pnl_series = []
        for step in range(steps):
            trader.tick(step, book)
            sim.step()
            drain()
            mid = book.mid()
            pnl_series.append(trader.net_pnl_dollars(mid) if mid is not None else (pnl_series[-1] if pnl_series else 0.0))
        seconds = time.perf_counter() - start
        client.close()
    finally:
        process.terminate()
        process.wait()
        listener.close()

    result = PaperResult(
        pnl_dollars=pnl_series[-1],
        fees_dollars=trader.fees,
        sharpe=sharpe(pnl_series),
        max_drawdown=max_drawdown(pnl_series),
        fills=trader.fills,
        volume=trader.volume,
        taker_share=trader.taker_volume / trader.volume if trader.volume else 0.0,
        final_inventory=trader.inventory,
        packets=book.packets,
        missed_messages=book.missed_messages,
        seconds=seconds,
    )
    return result, book


def listen(port: int, mm_config: MarketMakerConfig, latency_ms: float, seconds: float) -> None:
    """Paper-trade off a feed someone else is driving, with wall-clock time."""
    listener = FeedListener(port)
    book = FeedBook()
    trader = PaperMarketMaker(mm_config, latency=latency_ms / 1000)
    end = time.monotonic() + seconds
    print(f"listening on udp 127.0.0.1:{listener.port} for {seconds:g} s")
    while time.monotonic() < end:
        for packet in listener.packets():
            for message in book.new_messages(packet):
                trader.on_message(message, book)
                book.apply(message)
        trader.tick(time.monotonic(), book)
    mid = book.mid()
    pnl = trader.net_pnl_dollars(mid) if mid is not None else float("nan")
    print(f"packets {book.packets}, missed messages {book.missed_messages}")
    print(f"net P&L ${pnl:,.2f}, fees ${trader.fees:,.2f}, fills {trader.fills}, inventory {trader.inventory}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--steps", type=int, default=20_000)
    parser.add_argument("--seeds", type=int, default=3)
    parser.add_argument("--server", default=None, help="path to exchange_server (default build/exchange_server)")
    parser.add_argument("--listen", type=int, default=None, metavar="UDP_PORT",
                        help="only listen to a feed on this port, with wall-clock time")
    parser.add_argument("--seconds", type=float, default=10.0, help="how long to listen with --listen")
    parser.add_argument("--latency-ms", type=float, default=1.0, help="quote latency with --listen")
    args = parser.parse_args()
    config = MarketMakerConfig(**REALISTIC_FEES)

    if args.listen is not None:
        listen(args.listen, config, args.latency_ms, args.seconds)
        return

    print(f"Paper trading the default market maker (half spread 1, skew 0.1, fees, 2-step latency),\n"
          f"{args.steps:,} steps per run, order flow sent to exchange_server over TCP, fills simulated from its feed\n")
    from market_maker import REALISTIC_LATENCY, run_backtest
    from simulator import SimConfig

    print("Backtest: same seed and settings, but the market maker's orders really sit in the book.\n"
          "Paper, re-send each step: cancels and re-sends both quotes every step, like the backtest.\n"
          "Paper: keeps a quote (and its queue place) while its price is unchanged; the other columns are for this one.\n")
    print("| Market, seed | Backtest net PnL ($) | Paper, re-send each step ($) | Paper net PnL ($) | Fees ($) | Sharpe per 1k steps | Max drawdown ($) | Fills | Taker share | Packets | Missed msgs | Seconds |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|")
    for market, volatility in [("calm", 0.3), ("fast", 0.6)]:
        for seed in range(1, args.seeds + 1):
            b = run_backtest(args.steps, SimConfig(seed=seed, volatility=volatility), config, REALISTIC_LATENCY)
            resend, _ = run_paper_session(args.steps, seed, volatility, config, REALISTIC_LATENCY,
                                          server=args.server, keep_queue_position=False)
            r, _ = run_paper_session(args.steps, seed, volatility, config, REALISTIC_LATENCY, server=args.server)
            print(f"| {market}, {seed} | {b.pnl_dollars:,.2f} | {resend.pnl_dollars:,.2f} | {r.pnl_dollars:,.2f} | {r.fees_dollars:,.2f} | {r.sharpe:.2f} "
                  f"| {r.max_drawdown:,.2f} | {r.fills:,} | {r.taker_share:.0%} | {r.packets:,} "
                  f"| {r.missed_messages} | {r.seconds:.1f} |", flush=True)


if __name__ == "__main__":
    main()
