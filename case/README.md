# Case for the ESP32-S3 UPS bridge board

An OpenSCAD case for the ESP32-S3 "YN038-V1.1" dev board (63 × 28 mm, Wi-Fi module overhanging one end, header pins soldered on). Everything prints without supports, in PLA or PETG.

![Print layout](renders/print-layout.png)

| File | What it is |
|---|---|
| `stl/tray.stl` | The board stands on its header pins. Each pin row presses into a narrow slot in a rib, which grips the pins. The walls rise above everything on the board. One opening in the end wall takes both USB-C plugs. Below it, a dot marks the power port (COM/UART) and a ring marks the port for the UPS (USB/OTG). Two screw ears for mounting (set `ears = false` to drop them). |
| `stl/lid.stl` | A flat plate with a lip that presses inside the tray walls and clicks into a groove. Two ribs under the lid press down on the pin tips along each row, clamping the board onto the tray's ribs. It's exported upside down, the way it prints: flat plate on the bed, lip pointing up. |
| `stl/slot-test.stl` | Five short slotted ribs, 0.65 to 0.85 mm wide, labelled 65 to 85. Use it to tune the pin slots to your printer. |

![The USB end: a ring marks the UPS port and a dot the power port](renders/usb-end.png)

## Printing

1. Print `slot-test.stl` first. Push one end of a pin row into each slot and pick the snuggest one that still lets the header strip sit fully down. The STLs use 0.65 mm (`65`), which grips the 0.63 mm pins on these boards. If yours is different, set `slot_w` to that width and export the tray again (below).
2. Print `tray.stl` and `lid.stl` as they are, with no supports.
3. Press the board's pins into the tray's slots, plug in both cables through the end opening, and press the lid on until it clicks.

If the lid is too tight, raise `fit` from 0.15 to 0.2 or 0.25. If it's loose, lower it to 0.1.

## Adapting it

All sizes are parameters at the top of `ups-board-case.scad`, measured from the YN038-V1.1: board size, module overhang, pin length, how far the pin tips stick up above the board (`pin_top`), the USB-C connector height and position. For another board, measure those and change them. `part="assembly"` shows the board inside the case for checking the fit.

Export the STLs with [OpenSCAD](https://openscad.org/):

```bash
openscad -D 'part="tray"' -o stl/tray.stl ups-board-case.scad
openscad -D 'part="lid"'  -o stl/lid.stl  ups-board-case.scad
openscad -D 'part="slot_test"' -o stl/slot-test.stl ups-board-case.scad
```

## History

- v1: the lid's lip was modelled hanging in mid-air next to the lid wall, so it didn't print attached, and it would have hit the board's edge. The text was mirrored. The 1.3 mm pin slots were far too loose for 0.63 mm pins.
- v2: the lip is printed on top of the flat lid and kept above the board. The text was checked as assembled. 0.75 mm gripping slots, plus the slot test.
- v2.1: `slot_w` set to 0.65 mm from the slot test.
- v2.2: clamp ribs under the lid press on the pin tips, so the lid holds the board down.
- v2.3: dot and ring markings for the power and UPS ports.
