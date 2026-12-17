// Prints every field the parser finds in a HID report descriptor.
//   c++ -std=c++20 -I../components/hid_ups -o /tmp/dump dump_descriptor.cpp ../components/hid_ups/hid_parser.cpp
//   /tmp/dump fixtures/smc1500ic_report_descriptor.bin
#include "hid_parser.h"

#include <cstdio>
#include <vector>

using namespace esphome::hid_ups;

static void print_usage(Usage u) {
  const char *n = hid_usage_name(u);
  if (n)
    printf("%s", n);
  else
    printf("%02X:%02X", u.page, u.id);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s descriptor.bin\n", argv[0]);
    return 2;
  }
  FILE *fp = fopen(argv[1], "rb");
  if (!fp) {
    perror(argv[1]);
    return 1;
  }
  std::vector<uint8_t> buf(4096);
  size_t n = fread(buf.data(), 1, buf.size(), fp);
  fclose(fp);

  HidDescriptor d;
  bool ok = d.parse(buf.data(), n);
  printf("parsed=%d bytes=%zu fields=%zu power_page=%d report_ids=%d\n", ok, n, d.fields().size(), d.has_power_page(),
         d.uses_report_ids());
  static const char *types[] = {"In ", "Out", "Fea"};
  for (const auto &f : d.fields()) {
    printf("0x%02X %s bit%3u+%2u exp%3d unit%08X lmin%6d lmax%6d  ", f.report_id, types[(int) f.type], f.bit_offset,
           f.bit_size, f.unit_exponent, (unsigned) f.unit, (int) f.logical_min, (int) f.logical_max);
    for (size_t i = 0; i < f.path_len && i < MAX_PATH; i++) {
      print_usage(f.path[i]);
      printf(".");
    }
    print_usage(f.usage);
    printf("\n");
  }
  return 0;
}
