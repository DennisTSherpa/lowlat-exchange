"""Python listener for the exchange's UDP market-data feed.

Same format as cpp/include/exchange/market_data.hpp, decoded with the
standard `struct` module (little-endian, as on x86 and ARM Linux):

    packet  = header + messages
    header  = first sequence number (u64) | message count (u16)       10 bytes
    message = type (char) | side (u8) | price (i64) | quantity (u32)  14 bytes

    'L' level update: the new total quantity at this price (0 = level gone)
    'T' trade: `quantity` traded at `price`; `side` is the aggressor's side

FeedBook keeps a copy of the book from these messages, the same way the C++
BookBuilder does, and counts sequence-number gaps (lost packets).
"""

from __future__ import annotations

import socket
import struct
from dataclasses import dataclass

HEADER = struct.Struct("<QH")
MESSAGE = struct.Struct("<cBqI")
BUY, SELL = 0, 1  # same numbers as the C++ Side enum


@dataclass(frozen=True)
class Message:
    kind: str      # "L" (level update) or "T" (trade)
    side: int      # BUY or SELL
    price: int     # ticks
    quantity: int


def encode_packet(first_sequence: int, messages: list[Message]) -> bytes:
    """Builds a packet. The exchange does this in C++; tests use it to make packets."""
    body = b"".join(MESSAGE.pack(m.kind.encode(), m.side, m.price, m.quantity) for m in messages)
    return HEADER.pack(first_sequence, len(messages)) + body


def decode_packet(data: bytes) -> tuple[int, list[Message]] | None:
    """Returns (first sequence number, messages), or None if the packet is malformed."""
    if len(data) < HEADER.size:
        return None
    first, count = HEADER.unpack_from(data, 0)
    if len(data) != HEADER.size + count * MESSAGE.size:
        return None
    messages = []
    for i in range(count):
        kind, side, price, quantity = MESSAGE.unpack_from(data, HEADER.size + i * MESSAGE.size)
        messages.append(Message(kind.decode(), side, price, quantity))
    return first, messages


class FeedBook:
    """The listener's copy of the book: {price: total quantity} per side."""

    def __init__(self) -> None:
        self.levels: tuple[dict[int, int], dict[int, int]] = ({}, {})  # (bids, asks)
        self.next_sequence = 1
        self.packets = 0
        self.missed_messages = 0
        self.bad_packets = 0

    def new_messages(self, data: bytes) -> list[Message]:
        """Checks a packet's sequence number and returns the messages not seen before.

        Does not change the book: call apply() for each message after looking
        at it (the paper trader needs the book as it was just before each one).
        """
        decoded = decode_packet(data)
        if decoded is None:
            self.bad_packets += 1
            return []
        first, messages = decoded
        self.packets += 1
        if first > self.next_sequence:  # a packet was lost; the book may be stale now
            self.missed_messages += first - self.next_sequence
            self.next_sequence = first
        skip = self.next_sequence - first  # duplicates of messages already applied
        if skip >= len(messages):
            return []
        self.next_sequence = first + len(messages)
        return messages[skip:]

    def apply(self, message: Message) -> None:
        if message.kind != "L":
            return  # trades don't change the book by themselves; level updates follow them
        levels = self.levels[message.side]
        if message.quantity == 0:
            levels.pop(message.price, None)
        else:
            levels[message.price] = message.quantity

    def apply_packet(self, data: bytes) -> list[Message]:
        messages = self.new_messages(data)
        for message in messages:
            self.apply(message)
        return messages

    def quantity_at(self, side: int, price: int) -> int:
        return self.levels[side].get(price, 0)

    def best(self, side: int) -> int | None:
        levels = self.levels[side]
        if not levels:
            return None
        return max(levels) if side == BUY else min(levels)

    def mid(self) -> float | None:
        bid, ask = self.best(BUY), self.best(SELL)
        if bid is None or ask is None:
            return None
        return (bid + ask) / 2

    def depth(self, side: int, count: int) -> list[tuple[int, int]]:
        """Best first, same shape as OrderBook.depth."""
        prices = sorted(self.levels[side], reverse=(side == BUY))[:count]
        return [(p, self.levels[side][p]) for p in prices]

    @property
    def stale(self) -> bool:
        return self.missed_messages > 0


class FeedListener:
    """A non-blocking UDP socket on 127.0.0.1:port (0 lets the OS pick)."""

    def __init__(self, port: int = 0, receive_buffer: int = 8 << 20) -> None:
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, receive_buffer)
        self.sock.bind(("127.0.0.1", port))
        self.sock.setblocking(False)
        self.port = self.sock.getsockname()[1]

    def packets(self):
        """Yields every packet waiting right now, then stops."""
        while True:
            try:
                yield self.sock.recv(2048)
            except BlockingIOError:
                return

    def close(self) -> None:
        self.sock.close()
