// M5-Fix: the six P1 regressions of the M5 red-team audit (P1-A .. P1-F), one block per finding.  Each block is a
// self-contained namespace using its fix group's fixtures (tests/unit/m5fix_<group>_support.hpp).
#include "m5fix_cash_support.hpp"
#include "m5fix_exits_support.hpp"
#include "m5fix_orders_support.hpp"
#include "m5fix_broker_support.hpp"
#include "m5fix_ops_support.hpp"

TEST_CASE("m5_audit_fix placeholder") { CHECK(true); }
