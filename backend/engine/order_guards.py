"""Pre-submit guard exceptions and the HTTP mutation deadline context shared by the engine modules."""

from __future__ import annotations

import threading
import time
from typing import Any, Callable, Optional


class _KillSwitchBlockedOrder(ValueError):
    """Internal signal raised BEFORE any broker submission when kill-switch/latch intercepts an order.
    Subclasses ValueError so HTTP endpoints still return HTTP 400 seamlessly while compensation handlers
    can distinguish genuine pre-submit kill-gate blocks from post-submit DB write failures!
    """


class _InsufficientFundsBlockedOrder(ValueError):
    """Anti-default hard gate exception raised BEFORE any broker BUY submission when available USD cash
    (conservative min of local ledger minus reservations and live broker buying power) cannot cover the order.
    NEVER raised for SELL / take-profit / trailing-stop exits!
    """

    def __init__(self, message: str, block_code: str = "insufficient_cash") -> None:
        super().__init__(message)
        self.block_code = block_code


class MutationCancelledError(Exception):
    """P0-1 (Round 4): Raised when an HTTP mutation's caller timed out BEFORE reaching the broker/write point."""


_mutation_ctx = threading.local()


def run_with_mutation_context(
    cancel_evt: Optional[threading.Event],
    deadline_mono: Optional[float],
    broker_entered_evt: Optional[threading.Event],
    fn: Callable[..., Any],
    *args: Any,
) -> Any:
    """Attach a per-thread deadline/cancel context for queued HTTP mutations."""
    prev_cancel = getattr(_mutation_ctx, "cancel_evt", None)
    prev_deadline = getattr(_mutation_ctx, "deadline_mono", None)
    prev_broker = getattr(_mutation_ctx, "broker_entered_evt", None)
    _mutation_ctx.cancel_evt = cancel_evt
    _mutation_ctx.deadline_mono = deadline_mono
    _mutation_ctx.broker_entered_evt = broker_entered_evt
    try:
        return fn(*args)
    finally:
        _mutation_ctx.cancel_evt = prev_cancel
        _mutation_ctx.deadline_mono = prev_deadline
        _mutation_ctx.broker_entered_evt = prev_broker


def check_mutation_cancelled(stage: str = "") -> None:
    """Abort queued HTTP mutation cleanly if caller already timed out BEFORE broker/write commit."""
    cevt: Optional[threading.Event] = getattr(_mutation_ctx, "cancel_evt", None)
    if cevt is not None and cevt.is_set():
        raise MutationCancelledError(f"HTTP 請求已逾時取消（未送出委託：{stage or 'pre-commit'}）")
    dmono: Optional[float] = getattr(_mutation_ctx, "deadline_mono", None)
    if dmono is not None and time.monotonic() >= dmono:
        raise MutationCancelledError(f"HTTP 請求超過期限已自動中止（未送出委託：{stage or 'pre-commit'}）")


def mark_broker_entered() -> None:
    bevt: Optional[threading.Event] = getattr(_mutation_ctx, "broker_entered_evt", None)
    if bevt is not None:
        bevt.set()
