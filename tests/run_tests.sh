#!/bin/sh
# Builds and runs the desktop tests for the hid_ups component: the HID parser and
# decoder, and the Microlink client.
set -e
cd "$(dirname "$0")"
out="${TMPDIR:-/tmp}"
flags="-std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I../components/hid_ups"
c++ $flags -o "$out/hid_ups_test" test_hid_parser.cpp ../components/hid_ups/hid_parser.cpp \
  ../components/hid_ups/ups_decoder.cpp
c++ $flags -o "$out/microlink_test" test_microlink.cpp ../components/hid_ups/microlink.cpp
"$out/hid_ups_test" fixtures/smc1500ic_report_descriptor.bin
"$out/microlink_test" fixtures/smc1500ic_microlink_pages.bin
