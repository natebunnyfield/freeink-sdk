#!/bin/sh
# Builds and runs the SGM41562 charger decode (Picco) against a model charger.
# Fork (picco-a): upstream's run.sh also builds test_bq27220_capacity.cpp (from
# e040e9a); this fork has no BatteryMonitor::loadDesignCapacity(), so that
# suite is not carried. The stubs/ are e040e9a's, as of upstream 75990c2.
set -e
cd "$(dirname "$0")"
BUILD_DIR="${TMPDIR:-/tmp}/freeink-battery-tests"
mkdir -p "$BUILD_DIR"
c++ -std=c++17 -Wall -Wextra -Werror \
  -DFREEINK_DEVICE_PICCO=1 \
  -Istubs -I../../include -I../../../BoardConfig/include -I../../../XteinkDetect/test/host/stubs \
  test_sgm41562.cpp -o "$BUILD_DIR/test_sgm41562"
"$BUILD_DIR/test_sgm41562"
