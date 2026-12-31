"""Tests for the feed decoder, the order-entry client and the paper trader."""

import os
import sys
import unittest

HERE = os.path.dirname(__file__)
sys.path.insert(0, os.path.join(HERE, "..", "sim"))
sys.path.insert(0, os.path.join(HERE, "..", "backtest"))
sys.path.insert(0, os.path.join(HERE, "..", "paper"))

import exchange_py as ex  # noqa: E402
from feed import BUY, SELL, FeedBook, Message, decode_packet, encode_packet  # noqa: E402
from market_maker import MarketMakerConfig  # noqa: E402
from paper_trader import PaperMarketMaker, VirtualOrder, default_server, run_paper_session  # noqa: E402


def level(side, price, quantity):
    return Message("L", side, price, quantity)


def trade(aggressor, price, quantity):
    return Message("T", aggressor, price, quantity)


def make_book(*messages):
    book = FeedBook()
    for m in messages:
        book.apply(m)
    return book


def feed(trader, book, *messages):
    """Delivers messages the way the runner does: trader first, then the book."""
    for m in messages:
        trader.on_message(m, book)
        book.apply(m)


class FeedTest(unittest.TestCase):
    def test_packet_round_trip(self):
        messages = [level(BUY, 9_990, 7), trade(SELL, 9_990, 3), level(SELL, -5, 0)]
        data = encode_packet(42, messages)
        self.assertEqual(len(data), 10 + 3 * 14)  # same sizes as market_data.hpp
        self.assertEqual(decode_packet(data), (42, messages))

    def test_malformed_packets_are_rejected(self):
        data = encode_packet(1, [level(BUY, 100, 1)])
        self.assertIsNone(decode_packet(data[:5]))
        self.assertIsNone(decode_packet(data[:-1]))
        book = FeedBook()
        self.assertEqual(book.apply_packet(data[:-1]), [])
        self.assertEqual(book.bad_packets, 1)

    def test_book_gaps_and_duplicates(self):
        book = FeedBook()
        book.apply_packet(encode_packet(1, [level(BUY, 100, 5), level(SELL, 102, 4)]))
        self.assertEqual((book.best(BUY), book.best(SELL), book.mid()), (100, 102, 101.0))
        # A duplicate of what we already have changes nothing.
        self.assertEqual(book.apply_packet(encode_packet(2, [level(SELL, 102, 4)])), [])
        self.assertEqual(book.apply_packet(encode_packet(1, [level(BUY, 100, 9)])), [])
        self.assertEqual(book.quantity_at(BUY, 100), 5)
        self.assertFalse(book.stale)
        # Messages 3-6 lost: counted, and the book is marked stale.
        book.apply_packet(encode_packet(7, [level(BUY, 100, 0)]))
        self.assertEqual(book.missed_messages, 4)
        self.assertTrue(book.stale)
        self.assertIsNone(book.best(BUY))


class PaperFillTest(unittest.TestCase):
    def setUp(self):
        self.trader = PaperMarketMaker(MarketMakerConfig(size=5, maker_fee=0.001, taker_fee=0.003))
        self.book = make_book(level(BUY, 100, 7), level(SELL, 103, 4))

    def test_waits_behind_the_queue_at_its_price(self):
        self.trader.orders[BUY] = VirtualOrder(BUY, 100, 5, ahead=7)
        feed(self.trader, self.book, trade(SELL, 100, 5), level(BUY, 100, 2))
        self.assertEqual((self.trader.inventory, self.trader.orders[BUY].ahead), (0, 2))
        feed(self.trader, self.book, trade(SELL, 100, 6), level(BUY, 100, 0))
        self.assertEqual(self.trader.inventory, 4)  # 2 went to the orders ahead of us
        self.assertEqual(self.trader.cash, -400)
        self.assertAlmostEqual(self.trader.fees, 0.004)

    def test_cancels_only_shrink_the_queue_when_the_level_is_smaller(self):
        self.trader.orders[BUY] = VirtualOrder(BUY, 100, 5, ahead=7)
        feed(self.trader, self.book, level(BUY, 100, 10))  # someone joined behind us
        self.assertEqual(self.trader.orders[BUY].ahead, 7)
        feed(self.trader, self.book, level(BUY, 100, 3))  # cancels: at most 3 can be ahead now
        self.assertEqual(self.trader.orders[BUY].ahead, 3)

    def test_trade_through_our_price_fills_us_at_our_price(self):
        self.trader.orders[SELL] = VirtualOrder(SELL, 102, 5, ahead=0)
        feed(self.trader, self.book, trade(BUY, 103, 9))
        self.assertEqual((self.trader.inventory, self.trader.cash), (-5, 510))
        self.assertNotIn(SELL, self.trader.orders)  # fully filled
        feed(self.trader, self.book, trade(SELL, 100, 3))  # wrong side for an ask: nothing
        self.assertEqual(self.trader.inventory, -5)

    def test_crossing_order_that_rests_fills_us(self):
        self.trader.orders[BUY] = VirtualOrder(BUY, 101, 5, ahead=0)
        # A seller arrives at 101: nobody real bids there, so it rests, but it
        # would have traded with our bid.
        feed(self.trader, self.book, level(SELL, 101, 3))
        self.assertEqual(self.trader.inventory, 3)
        feed(self.trader, self.book, level(SELL, 101, 1))  # shrinking is not a new seller
        self.assertEqual(self.trader.inventory, 3)


class PaperQuotingTest(unittest.TestCase):
    def test_quotes_go_live_after_the_latency(self):
        trader = PaperMarketMaker(MarketMakerConfig(half_spread=1, skew=0.0), latency=2)
        book = make_book(level(BUY, 98, 4), level(SELL, 104, 4))  # mid 101
        trader.tick(0, book)
        trader.tick(1, book)
        self.assertEqual(trader.orders, {})
        trader.tick(2, book)
        self.assertEqual((trader.orders[BUY].price, trader.orders[SELL].price), (100, 102))
        self.assertEqual(trader.orders[BUY].ahead, 0)

    def test_keeps_queue_place_while_price_is_unchanged(self):
        trader = PaperMarketMaker(MarketMakerConfig(half_spread=2, skew=0.0))
        book = make_book(level(BUY, 99, 4), level(SELL, 103, 4))  # mid 101, quotes 99 / 103
        trader.tick(0, book)
        self.assertEqual(trader.orders[BUY].ahead, 4)
        feed(trader, book, trade(SELL, 99, 3), level(BUY, 99, 1))
        trader.tick(1, book)
        self.assertEqual(trader.orders[BUY].ahead, 1)
        resend = PaperMarketMaker(MarketMakerConfig(half_spread=2, skew=0.0), keep_queue_position=False)
        resend.tick(0, book)
        feed(resend, book, level(BUY, 99, 6))
        resend.tick(1, book)
        self.assertEqual(resend.orders[BUY].ahead, 6)  # back of the queue every tick

    def test_crossing_quote_trades_as_taker(self):
        trader = PaperMarketMaker(MarketMakerConfig(half_spread=1, size=5, skew=0.0, taker_fee=0.003), latency=1)
        book = make_book(level(BUY, 100, 4), level(SELL, 102, 4))
        trader.tick(0, book)  # decides 100 / 102 (mid 101)
        feed(trader, book, level(SELL, 102, 0), level(SELL, 105, 2), level(BUY, 100, 0), level(BUY, 103, 1))
        trader.tick(1, book)  # the old decision goes live: bid 100 is fine, ask 102 now crosses bid 103
        self.assertEqual(trader.inventory, -1)
        self.assertEqual(trader.cash, 103)  # sold at the bid it hit, not at its own price
        self.assertAlmostEqual(trader.fees, 0.003)
        self.assertEqual(trader.taker_volume, 1)

    def test_position_limit_stops_buying(self):
        trader = PaperMarketMaker(MarketMakerConfig(max_inventory=10, skew=0.0), inventory=10)
        trader.tick(0, make_book(level(BUY, 98, 4), level(SELL, 104, 4)))
        self.assertNotIn(BUY, trader.orders)
        self.assertIn(SELL, trader.orders)


@unittest.skipUnless(os.path.exists(default_server()), "build exchange_server first")
class PaperSessionTest(unittest.TestCase):
    def test_feed_copy_matches_the_server_book_and_trader_makes_trades(self):
        shadow = ex.OrderBook()  # the same order flow, applied in-process
        result, book = run_paper_session(2_000, 7, 0.3, MarketMakerConfig(maker_fee=0.001, taker_fee=0.003),
                                         shadow=shadow)
        self.assertEqual(result.missed_messages, 0)
        self.assertEqual(book.bad_packets, 0)
        for side, ex_side in ((BUY, ex.Side.Buy), (SELL, ex.Side.Sell)):
            self.assertEqual(book.depth(side, 1000), shadow.depth(ex_side, 1000))
        self.assertGreater(result.fills, 50)
        self.assertGreater(result.fees_dollars, 0)
        self.assertGreater(result.packets, 1000)


if __name__ == "__main__":
    unittest.main()
