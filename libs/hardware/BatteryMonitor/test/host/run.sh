#!/bin/sh
# Builds and runs three suites: the SGM41562 charger decode (Picco) against a model
# charger, the AW32001 that some Picco units carry instead, and the BQ27220 Design
# Capacity load against a model gauge.
set -e
cd "$(dirname "$0")"
BUILD_DIR="${TMPDIR:-/tmp}/freeink-battery-tests"
mkdir -p "$BUILD_DIR"
c++ -std=c++17 -Wall -Wextra -Werror \
  -DFREEINK_DEVICE_PICCO=1 \
  -Istubs -I../../include -I../../../BoardConfig/include -I../../../XteinkDetect/test/host/stubs \
  test_sgm41562.cpp -o "$BUILD_DIR/test_sgm41562"
"$BUILD_DIR/test_sgm41562"
c++ -std=c++17 -Wall -Wextra -Werror \
  -DFREEINK_DEVICE_PICCO=1 \
  -Istubs -I../../include -I../../../BoardConfig/include -I../../../XteinkDetect/test/host/stubs \
  test_aw32001.cpp -o "$BUILD_DIR/test_aw32001"
"$BUILD_DIR/test_aw32001"
c++ -std=c++17 -Wall -Wextra -Werror \
  -DFREEINK_DEVICE_X3=1 -DFREEINK_DEVICE_X4=1 -DFREEINK_BATTERY_I2C_GAUGE=1 \
  -Istubs -I../../include -I../../../BoardConfig/include -I../../../XteinkDetect/test/host/stubs \
  test_bq27220_capacity.cpp -o "$BUILD_DIR/test_bq27220_capacity"
"$BUILD_DIR/test_bq27220_capacity"
