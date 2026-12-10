"""Pytest bootstrap: isolate backend.main from workspace production DB & secrets."""

from __future__ import annotations

import os

# P2-14: Ensure importing backend.main during tests NEVER touches data/grid_trader.db
# or connects to a live broker configured in the workspace!
os.environ.setdefault("GRIDTRADER_DB_PATH", ":memory:")
