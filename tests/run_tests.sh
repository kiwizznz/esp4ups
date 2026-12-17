#!/bin/sh
# Builds and runs the desktop tests for the hid_ups parser and decoder.
set -e
cd "$(dirname "$0")"
out="${TMPDIR:-/tmp}/hid_ups_test"
c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -I../components/hid_ups \
  -o "$out" test_hid_parser.cpp ../components/hid_ups/hid_parser.cpp ../components/hid_ups/ups_decoder.cpp
"$out" fixtures/smc1500ic_report_descriptor.bin
