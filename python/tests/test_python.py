"""Tests for the Python side. Uses only the standard library (unittest).

Run from the repository root after building:
    PYTHONPATH=build/python python3 -m unittest discover -s python/tests -v
"""

import os
import sys
import unittest

HERE = os.path.dirname(__file__)
sys.path.insert(0, os.path.join(HERE, "..", "sim"))
sys.path.insert(0, os.path.join(HERE, "..", "backtest"))

import exchange_py as ex  # noqa: E402
from market_maker import MarketMaker, MarketMakerConfig, run_backtest  # noqa: E402
from metrics import block_pnl, max_drawdown, sharpe  # noqa: E402
from simulator import IdGenerator, MarketSimulator, SimConfig  # noqa: E402


class BindingsTest(unittest.TestCase):
    def test_limit_orders_match_at_resting_price(self):
        book = ex.OrderBook()
        self.assertEqual(book.add_limit(1, ex.Side.Sell, 100, 5), [])
        trades = book.add_limit(2, ex.Side.Buy, 105, 3)
        self.assertEqual(len(trades), 1)
        self.assertEqual((trades[0].maker_id, trades[0].taker_id), (1, 2))
        self.assertEqual((trades[0].price, trades[0].quantity), (100, 3))
        self.assertEqual(book.volume_at(ex.Side.Sell, 100), 2)

    def test_empty_book_returns_none(self):
        book = ex.OrderBook()
        self.assertIsNone(book.best_bid())
        self.assertIsNone(book.best_ask())

    def test_market_order_and_cancel(self):
        book = ex.OrderBook()
        book.add_limit(1, ex.Side.Buy, 99, 4)
        book.add_limit(2, ex.Side.Buy, 98, 4)
        self.assertTrue(book.cancel(2))
        self.assertFalse(book.has_order(2))
        trades = book.add_market(3, ex.Side.Sell, 10)
        self.assertEqual(sum(t.quantity for t in trades), 4)
        self.assertEqual(book.order_count(), 0)


class SimulatorTest(unittest.TestCase):
    def run_sim(self, seed, steps=500):
        book = ex.OrderBook()
        sim = MarketSimulator(book, IdGenerator(), SimConfig(seed=seed))
        trades = []
        for _ in range(steps):
            trades += [(t.maker_id, t.taker_id, t.price, t.quantity) for t in sim.step()]
        return trades, book

    def test_same_seed_gives_same_trades(self):
        self.assertEqual(self.run_sim(seed=3)[0], self.run_sim(seed=3)[0])
        self.assertNotEqual(self.run_sim(seed=3)[0], self.run_sim(seed=4)[0])

    def test_builds_a_two_sided_book(self):
        trades, book = self.run_sim(seed=1)
        self.assertGreater(len(trades), 0)
        self.assertIsNotNone(book.best_bid())
        self.assertIsNotNone(book.best_ask())
        self.assertLess(book.best_bid(), book.best_ask())


class MarketMakerTest(unittest.TestCase):
    def test_accounting_for_a_round_trip(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        book.add_limit(ids.next(), ex.Side.Buy, 95, 100)   # someone else's bid
        book.add_limit(ids.next(), ex.Side.Sell, 105, 100)  # someone else's ask
        mm = MarketMaker(book, ids, MarketMakerConfig(half_spread=2, size=5, skew=0))

        mm.requote(fair_price=100)  # mid is 100, so it quotes 98 / 102
        self.assertEqual(book.best_bid(), 98)
        self.assertEqual(book.best_ask(), 102)

        # A seller hits our bid, then a buyer lifts our ask.
        mm.on_trades(book.add_market(ids.next(), ex.Side.Sell, 5), fair_price=100)
        self.assertEqual(mm.inventory, 5)
        mm.on_trades(book.add_market(ids.next(), ex.Side.Buy, 5), fair_price=100)
        self.assertEqual(mm.inventory, 0)

        self.assertEqual(mm.cash, (102 - 98) * 5)  # earned the spread
        self.assertEqual(mm.edge_ticks, 2 * 5 + 2 * 5)
        self.assertEqual(mm.fills, 2)

    def test_skew_moves_quotes_against_inventory(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        book.add_limit(ids.next(), ex.Side.Buy, 90, 100)
        book.add_limit(ids.next(), ex.Side.Sell, 110, 100)
        mm = MarketMaker(book, ids, MarketMakerConfig(half_spread=2, size=5, skew=0.5))
        mm.inventory = 10  # long 10 shares, so quotes shift down by 5 ticks
        mm.requote(fair_price=100)
        self.assertEqual(book.best_bid(), 93)
        self.assertEqual(book.best_ask(), 97)

    def test_backtest_is_repeatable(self):
        a = run_backtest(1000, SimConfig(seed=5), MarketMakerConfig())
        b = run_backtest(1000, SimConfig(seed=5), MarketMakerConfig())
        self.assertEqual(a.pnl_series, b.pnl_series)
        self.assertGreater(a.fills, 0)


    def test_fees_maker_and_taker(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        book.add_limit(ids.next(), ex.Side.Buy, 95, 100)
        book.add_limit(ids.next(), ex.Side.Sell, 105, 100)
        config = MarketMakerConfig(half_spread=2, size=5, skew=0, maker_fee=0.001, taker_fee=0.003)
        mm = MarketMaker(book, ids, config)
        mm.requote(fair_price=100)
        mm.on_trades(book.add_market(ids.next(), ex.Side.Sell, 5), fair_price=100)  # our bid is hit: maker
        self.assertAlmostEqual(mm.fees, 5 * 0.001)
        # Quote an ask that crosses someone's bid at 99: it trades on arrival, so it pays the taker fee.
        book.add_limit(ids.next(), ex.Side.Buy, 99, 5)
        mm.send_quotes((None, 99), fair_price=100)
        self.assertEqual(mm.inventory, 0)
        self.assertAlmostEqual(mm.fees, 5 * 0.001 + 5 * 0.003)
        self.assertEqual(mm.taker_volume, 5)
        # Bought 5 at 98, sold 5 at 99: one tick (one cent) per share, minus fees.
        self.assertAlmostEqual(mm.net_pnl_dollars(100), 5 * 0.01 - 5 * 0.004)

    def test_mid_ignores_our_own_quotes(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        book.add_limit(ids.next(), ex.Side.Buy, 90, 100)
        book.add_limit(ids.next(), ex.Side.Sell, 110, 100)
        mm = MarketMaker(book, ids, MarketMakerConfig(half_spread=2, size=5, skew=0))
        mm.requote(fair_price=100)
        self.assertEqual(book.best_bid(), 98)
        # Our quotes are now the best prices, but the mid of everyone else is still 100.
        self.assertEqual(mm.decide_quotes(), (98, 102))

    def test_position_limit_checked_when_orders_arrive(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        book.add_limit(ids.next(), ex.Side.Buy, 90, 100)
        book.add_limit(ids.next(), ex.Side.Sell, 110, 100)
        mm = MarketMaker(book, ids, MarketMakerConfig(half_spread=2, size=5, skew=0, max_inventory=5))
        quotes = mm.decide_quotes()  # decided while flat: both sides
        mm.inventory = 5             # but by the time they arrive we are at the limit
        mm.send_quotes(quotes, fair_price=100)
        self.assertEqual(book.best_bid(), 90)  # no new bid
        self.assertEqual(book.best_ask(), 102)

    def test_keep_queue_keeps_order_while_price_unchanged(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        book.add_limit(ids.next(), ex.Side.Buy, 90, 100)
        book.add_limit(ids.next(), ex.Side.Sell, 110, 100)
        keep = MarketMaker(book, ids, MarketMakerConfig(half_spread=2, size=5, skew=0, keep_queue=True))
        keep.send_quotes((98, 102), fair_price=100)
        first_ids = set(keep._my_orders)
        keep.send_quotes((98, 102), fair_price=100)
        self.assertEqual(set(keep._my_orders), first_ids)  # same orders, same queue place
        keep.send_quotes((97, 102), fair_price=100)        # bid moves, ask stays
        bid_ids = [i for i, (s, _, _) in keep._my_orders.items() if s == ex.Side.Buy]
        ask_ids = [i for i, (s, _, _) in keep._my_orders.items() if s == ex.Side.Sell]
        self.assertNotIn(bid_ids[0], first_ids)
        self.assertIn(ask_ids[0], first_ids)
        self.assertEqual((book.best_bid(), book.best_ask()), (97, 102))
        self.assertFalse(book.has_order(min(first_ids)))    # old bid was cancelled

    def test_resend_goes_to_back_of_queue(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        mm = MarketMaker(book, ids, MarketMakerConfig(size=5, skew=0))  # keep_queue off
        mm.send_quotes((98, 102), fair_price=100)
        first_ids = set(mm._my_orders)
        other = ids.next()
        book.add_limit(other, ex.Side.Buy, 98, 5)  # someone joins behind us
        mm.send_quotes((98, 102), fair_price=100)
        self.assertFalse(first_ids & set(mm._my_orders))  # both re-sent
        # Now the other trader is ahead of us: a sell of 5 fills them, not us.
        trades = book.add_limit(ids.next(), ex.Side.Sell, 98, 5)
        self.assertEqual([t.maker_id for t in trades], [other])

    def test_keep_queue_replaces_a_filled_quote(self):
        book = ex.OrderBook()
        ids = IdGenerator()
        mm = MarketMaker(book, ids, MarketMakerConfig(size=5, skew=0, keep_queue=True))
        mm.send_quotes((98, 102), fair_price=100)
        mm.on_trades(book.add_limit(ids.next(), ex.Side.Sell, 98, 5), fair_price=100)
        self.assertEqual(mm.inventory, 5)
        mm.send_quotes((98, 102), fair_price=100)
        self.assertEqual(book.depth(ex.Side.Buy, 1), [(98, 5)])  # a fresh bid is back

    def test_keep_queue_backtest_runs_and_repeats(self):
        config = MarketMakerConfig(keep_queue=True, maker_fee=0.001, taker_fee=0.003)
        a = run_backtest(2000, SimConfig(seed=5, volatility=0.6), config, 2)
        b = run_backtest(2000, SimConfig(seed=5, volatility=0.6), config, 2)
        self.assertEqual(a.pnl_series, b.pnl_series)
        self.assertLessEqual(a.max_abs_inventory, config.max_inventory)

    def test_latency_and_fees_cost_money(self):
        def run(**kwargs):
            latency = kwargs.pop("latency", 0)
            return run_backtest(3000, SimConfig(seed=7, volatility=0.6), MarketMakerConfig(**kwargs), latency)

        free = run()
        with_fees = run(maker_fee=0.001, taker_fee=0.003)
        slow = run(maker_fee=0.001, taker_fee=0.003, latency=3)
        self.assertEqual(free.fills, with_fees.fills)  # fees don't change what trades
        self.assertAlmostEqual(free.pnl_dollars - with_fees.pnl_dollars, with_fees.fees_dollars)
        self.assertLess(slow.pnl_dollars, with_fees.pnl_dollars)


class MetricsTest(unittest.TestCase):
    def test_max_drawdown(self):
        self.assertEqual(max_drawdown([0, 10, 4, 12, 6]), 6)
        self.assertEqual(max_drawdown([1, 2, 3]), 0)
        self.assertEqual(max_drawdown([-5, 2]), 5)  # falls from the starting zero

    def test_block_pnl_and_sharpe(self):
        self.assertEqual(block_pnl([1, 2, 3, 5, 6, 9], 2), [2, 3, 4])
        self.assertAlmostEqual(sharpe([1, 2, 3, 5, 6, 9], 2), 3 / 1)
        self.assertEqual(sharpe([1, 2, 3, 4], 2), 0.0)  # no variation: defined as 0


if __name__ == "__main__":
    unittest.main()
