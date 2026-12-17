// Case for the ESP32-S3 "YN038-V1.1" dev board (N16R8, two USB-C ports) used as a
// UPS-to-Home Assistant bridge. Two parts, printed without supports:
//   tray: the board stands on its header pins. Each pin row presses into a narrow slot
//         in a rib, which grips the pins. Walls rise above the tallest part on the board.
//   lid:  a flat plate with a lip that presses inside the tray walls and clicks into a
//         groove. Two ribs under the lid press down on the pin tips along each row, so the
//         board is clamped between the lid and the tray's ribs.
//
// Render one part:  openscad -D 'part="tray"' -o stl/tray.stl ups-board-case.scad
//                   openscad -D 'part="lid"'  -o stl/lid.stl  ups-board-case.scad
//                   openscad -D 'part="slot_test"' -o stl/slot-test.stl ups-board-case.scad
//
// Everything is modelled as assembled. The lid is turned over only for export, so the
// text reads correctly once the lid is on (it prints mirrored on the bed, as it should).
//
// Coordinates: looking down on the board's top (ESP32 module side), USB-C ports on the
// left (x = 0), x along the board's length, y across its width.
//
// Sizes measured from YN038-V1.1 boards, except first_pin_x (from a photo; the pin
// slots have slack at each end to cover it). For another board, change the [Board] values.

part = "both";  // "tray", "lid", "both" (print layout), "assembly" (preview), "slot_test"

/* [Board] */
board_len = 63.0;         // PCB length
board_wid = 28.0;         // PCB width
pcb_t = 1.6;              // PCB thickness
row_spacing = 25.4;       // centre-to-centre distance between the two pin rows (10 x 2.54)
pins_per_row = 22;
first_pin_x = 7.5;        // EST from the USB end of the PCB to the centre of the first pin
pin_pitch = 2.54;
pin_t = 0.63;             // square pins, measured
header_t = 2.5;           // black plastic strip under the board
pin_below = 6.0;          // pin length below the plastic strip
pin_top = 1.4;            // how far the pin tips stick up above the PCB's top (measured)
top_height = 3.4;         // tallest part on top of the PCB (the USB-C sockets)
module_overhang = 6.6;    // ESP32 module sticks out past the PCB at the far end from the USB ports
module_wid = 18.0;        // centred across the width

/* [USB-C ports, on the x = 0 end] */
usb_y = [8.45, board_wid - 8.45];  // centre of each socket, measured from the nearer long edge
// usb_y[0] is the power port (USB_UART), usb_y[1] the one to the UPS (USB_OTG). Looking down
// on the board with the ports at the top, power is top left and OTG top right.
mark_d = 3.4;             // markings below the opening: a dot for power, a ring for OTG
usb_overhang = 1.0;       // how far the sockets stick out past the PCB edge
usb_plug_w = 12.5;        // per plug; the two openings merge into one
usb_plug_h = 8.0;

/* [Case] */
wall = 2.0;
floor_t = 1.6;
clear = 0.4;              // gap around the PCB
slot_w = 0.65;            // pin slot as drawn, for 0.63 mm pins. Printers shrink slots a little;
                          // print slot-test.stl and use the snuggest width that seats fully.
slot_end_slack = 2.4;     // extra slot length past the first and last pin
rib_w = 4.0;              // width of each slotted rib under a pin row
lid_gap = 1.5;            // air between the tallest part and the bottom of the lid's lip
lid_t = 2.0;              // lid plate thickness
lip_h = 3.0;              // how far the lid's lip reaches down inside the tray walls
lip_t = 1.6;              // lip thickness (4 lines with a 0.4 mm nozzle)
fit = 0.15;               // lip-to-wall clearance per side; raise to 0.2-0.25 if the lid is tight
snap_d = 0.4;             // how far the snap bumps stand out from the lip
clamp_w = 1.6;            // lid ribs that press down on the pin tips along each row
clamp_squeeze = 0.3;      // how far past the pin tips the clamp ribs reach; the tips dig in slightly
ears = true;              // screw ears on the tray for wall mounting
ear_hole = 3.5;

$fn = 48;
eps = 0.01;

// Derived heights, from the outside bottom of the tray
rib_h = pin_below + 1.0;                    // slot is deeper than the pins, so they never bottom out
pcb_z = floor_t + rib_h + header_t;         // underside of the PCB
pcb_top = pcb_z + pcb_t;
wall_top = pcb_top + top_height + lid_gap + lip_h;
usb_z = pcb_top + top_height / 2;           // USB-C socket centre height
snap_z = wall_top - lip_h / 2;

in_len = board_len + module_overhang + 2 * clear;
in_wid = board_wid + 2 * clear;
out_len = in_len + 2 * wall;
out_wid = in_wid + 2 * wall;

// PCB origin inside the tray
bx = wall + clear;
by = wall + clear;
row_y = [board_wid / 2 - row_spacing / 2, board_wid / 2 + row_spacing / 2];
slot_x0 = first_pin_x - slot_end_slack;
slot_len = (pins_per_row - 1) * pin_pitch + 2 * slot_end_slack;

module rounded_box(l, w, h, r = 2) {
  hull() for (x = [r, l - r], y = [r, w - r]) translate([x, y, 0]) cylinder(r = r, h = h);
}

// One opening in the end wall covering both plugs.
module usb_opening() {
  y0 = min(usb_y) - usb_plug_w / 2;
  y1 = max(usb_y) + usb_plug_w / 2;
  translate([-1, by + y0, usb_z - usb_plug_h / 2]) cube([wall + 1 + eps, y1 - y0, usb_plug_h]);
}

// A rib with a pin slot along its length (along x).
module slotted_rib(len, sw) {
  difference() {
    translate([0, -rib_w / 2, 0]) cube([len, rib_w, rib_h]);
    translate([1.0, -sw / 2, 0.6]) cube([len - 2.0, sw, rib_h]);
    // lead-in chamfer so the pins find the slot
    translate([1.0, 0, rib_h]) rotate([90, 0, 90]) linear_extrude(len - 2.0)
      polygon([[-0.8, 0.1], [0.8, 0.1], [0, -0.8]]);
  }
}

module tray() {
  difference() {
    union() {
      rounded_box(out_len, out_wid, wall_top);
      if (ears)
        for (x = [out_len * 0.3, out_len * 0.7])
          hull() for (s = [-1, 1])
            translate([x, out_wid / 2 + s * (out_wid / 2 + 6), 0]) cylinder(d = ear_hole + 6, h = floor_t + 1);
    }
    translate([wall, wall, floor_t]) cube([in_len, in_wid, wall_top]);
    usb_opening();
    // port markings, cut 0.6 mm into the end wall below each port
    mark_z = (usb_z - usb_plug_h / 2) / 2 + 0.5;
    translate([-eps, by + usb_y[0], mark_z]) rotate([0, 90, 0]) cylinder(d = mark_d, h = 0.6 + eps);
    translate([-eps, by + usb_y[1], mark_z]) rotate([0, 90, 0]) difference() {
      cylinder(d = mark_d, h = 0.6 + eps);
      translate([0, 0, -1]) cylinder(d = mark_d - 1.6, h = 3);
    }
    // snap grooves inside the long walls
    for (y = [wall, out_wid - wall])
      translate([out_len / 2, y, snap_z])
        rotate([0, 90, 0]) cylinder(r = snap_d + 0.15, h = out_len * 0.5 + 2, center = true, $fn = 24);
    if (ears)
      for (x = [out_len * 0.3, out_len * 0.7], s = [-1, 1])
        translate([x, out_wid / 2 + s * (out_wid / 2 + 6), -eps]) cylinder(d = ear_hole, h = floor_t + 2);
    // floor vents between the ribs
    for (i = [0 : 5])
      translate([wall + 10 + i * (in_len - 20) / 5 - 1, out_wid / 2 - 6, -eps]) cube([2, 12, floor_t + 2 * eps]);
  }
  for (ry = row_y)
    translate([bx + slot_x0 - 1.0, by + ry, floor_t - eps]) slotted_rib(slot_len + 2.0, slot_w);
}

// Modelled in place, sitting on top of the tray.
module lid() {
  lo = wall + fit;                    // lip outer edge, from the case's outer edge
  ll = out_len - 2 * lo;
  lw = out_wid - 2 * lo;
  clamp_z = pcb_top + pin_top - clamp_squeeze;
  for (ry = row_y)
    translate([bx + first_pin_x - pin_pitch / 2, by + ry - clamp_w / 2, clamp_z])
      cube([pins_per_row * pin_pitch, clamp_w, wall_top - clamp_z + eps]);
  difference() {
    union() {
      translate([0, 0, wall_top]) rounded_box(out_len, out_wid, lid_t);
      translate([lo, lo, wall_top - lip_h]) cube([ll, lw, lip_h + eps]);
      // snap bumps on the long sides of the lip
      for (y = [lo, out_wid - lo])
        translate([out_len / 2, y, snap_z])
          rotate([0, 90, 0]) cylinder(r = snap_d, h = out_len * 0.5, center = true, $fn = 24);
    }
    translate([lo + lip_t, lo + lip_t, wall_top - lip_h - 1]) cube([ll - 2 * lip_t, lw - 2 * lip_t, lip_h + 1]);
    // vent slots over the ESP32 module end
    for (i = [0 : 7])
      translate([bx + board_len * 0.52 + i * 3.5, out_wid / 2 - 8, wall_top - 1]) cube([1.6, 16, lid_t + 2]);
    // name cut into the top
    translate([bx + 17, out_wid / 2, wall_top + lid_t - 0.6]) linear_extrude(1)
      text("UPS", size = 6, halign = "center", valign = "center", font = "Liberation Sans:style=Bold");
  }
}

// Lid turned over, top face on the bed.
module lid_for_print() {
  translate([0, out_wid, wall_top + lid_t]) rotate([180, 0, 0]) lid();
}

// Five short slotted ribs, widths 0.65 to 0.85 mm, to find the width that grips the pins.
// Push one end of a pin row into each; set slot_w to the snug one that still goes in fully.
module slot_test() {
  widths = [0.65, 0.70, 0.75, 0.80, 0.85];
  pitch = 10;
  translate([0, 0, 0]) cube([pitch * len(widths), 24, 1.2]);
  for (i = [0 : len(widths) - 1]) {
    translate([i * pitch + pitch / 2, 8, 1.2 - eps]) rotate([0, 0, 90]) slotted_rib(14, widths[i]);
    translate([i * pitch + pitch / 2, 3.5, 1.2 - eps]) linear_extrude(0.6)
      text(str(round(widths[i] * 100)), size = 3.5, halign = "center", valign = "center",
           font = "Liberation Sans:style=Bold");
  }
}

module board_ghost() {
  color("teal", 0.6) translate([bx, by, pcb_z]) cube([board_len, board_wid, pcb_t]);
  color("black", 0.6) for (ry = row_y)
    translate([bx + first_pin_x - pin_pitch / 2, by + ry - 1.27, pcb_z - header_t])
      cube([pins_per_row * pin_pitch, 2.54, header_t]);
  color("gold") for (ry = row_y, i = [0 : pins_per_row - 1])
    translate([bx + first_pin_x + i * pin_pitch - pin_t / 2, by + ry - pin_t / 2, pcb_z - header_t - pin_below])
      cube([pin_t, pin_t, pin_below + header_t + pcb_t + pin_top]);
  color("silver") for (y = usb_y)
    translate([bx - usb_overhang, by + y - 4.5, pcb_top]) cube([7.5, 9, top_height]);
  color("silver") translate([bx + board_len - 18, by + (board_wid - module_wid) / 2, pcb_top])
    cube([18 + module_overhang, module_wid, 3.2]);
}

if (part == "tray") tray();
else if (part == "lid") lid_for_print();
else if (part == "slot_test") slot_test();
else if (part == "assembly") {
  tray();
  board_ghost();
  color("orange", 0.45) lid();
} else {
  tray();
  translate([0, out_wid + 20, 0]) lid_for_print();
}
