"""Deterministic session identity for in-process broker doubles on temporary ledgers."""
from backend.brokers.base import BrokerAdapter
from backend.brokers.shioaji_common import account_digest
from backend.database import LIVE_ACCOUNT_IDS


class SyntheticBrokerAdapter(BrokerAdapter):
    def order_account_identity(self):
        return ("S" if "_tw_" in self.broker_type else "H", "synthetic", "fixture")

    def attach(self, engine):
        if engine.db.active_mode in LIVE_ACCOUNT_IDS:
            assert engine.db.verify_live_account(self.broker_type, account_digest(self.order_account_identity()))
        engine.broker = self
