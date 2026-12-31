"""Python client for the exchange's TCP order entry (see cpp/include/exchange/wire.hpp).

    request  = type (u8) | side (u8) | order id (u64) | price (i64) | quantity (u32)  22 bytes
    response = status (char 'A'/'R') | order id (u64) | filled (u32) | trades (u32)    17 bytes

RemoteBook lets the market simulator send its order flow to a running
exchange_server instead of an in-process book, so the server publishes it on
its market-data feed. Only the simulator (the "other traders") uses it: the
paper trader never sends orders anywhere.
"""

from __future__ import annotations

import socket
import struct

import exchange_py as ex

REQUEST = struct.Struct("<BBQqI")
RESPONSE = struct.Struct("<cQII")
ADD_LIMIT, ADD_MARKET, CANCEL = 0, 1, 2  # same numbers as the C++ EventType enum


class OrderEntryClient:
    def __init__(self, port: int, host: str = "127.0.0.1") -> None:
        self.sock = socket.create_connection((host, port))
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def send(self, kind: int, side: int, order_id: int, price: int, quantity: int) -> tuple[bool, int]:
        """Sends one request and waits for its response: (accepted, filled quantity)."""
        self.sock.sendall(REQUEST.pack(kind, side, order_id, price, quantity))
        data = b""
        while len(data) < RESPONSE.size:
            chunk = self.sock.recv(RESPONSE.size - len(data))
            if not chunk:
                raise ConnectionError("exchange closed the connection")
            data += chunk
        status, _, filled, _ = RESPONSE.unpack(data)
        return status == b"A", filled

    def close(self) -> None:
        self.sock.close()


def _side(side: ex.Side) -> int:
    return 0 if side == ex.Side.Buy else 1


class RemoteBook:
    """The parts of ex.OrderBook that MarketSimulator uses, sent over TCP.

    The server only says how much of an order filled, not who it traded
    with, so add_limit/add_market return no Trade objects. The simulator
    does not need them. If `shadow` is given, every request is also applied
    to that in-process book (tests use this to check the feed copy).
    """

    def __init__(self, client: OrderEntryClient, shadow: ex.OrderBook | None = None) -> None:
        self.client = client
        self.shadow = shadow
        self._resting: set[int] = set()  # orders that rested when added (may have filled since)

    def add_limit(self, order_id: int, side: ex.Side, price: int, quantity: int) -> list:
        if self.shadow is not None:
            self.shadow.add_limit(order_id, side, price, quantity)
        _, filled = self.client.send(ADD_LIMIT, _side(side), order_id, price, quantity)
        if filled < quantity:
            self._resting.add(order_id)
        return []

    def add_market(self, order_id: int, side: ex.Side, quantity: int) -> list:
        if self.shadow is not None:
            self.shadow.add_market(order_id, side, quantity)
        self.client.send(ADD_MARKET, _side(side), order_id, 0, quantity)
        return []

    def has_order(self, order_id: int) -> bool:
        return order_id in self._resting

    def cancel(self, order_id: int) -> bool:
        if self.shadow is not None:
            self.shadow.cancel(order_id)
        self._resting.discard(order_id)
        accepted, _ = self.client.send(CANCEL, 0, order_id, 0, 0)
        return accepted
