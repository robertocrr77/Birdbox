# V2 validation

`light_policy_test.c` exercises the actual C light policy without ESP-IDF or
hardware. On Windows, build with a host-capable Clang/LLD (the installed
Espressif esp-clang includes these):

```powershell
clang --target=x86_64-pc-windows-msvc -ffreestanding -nostdlib -fuse-ld=lld -O1 '-Wl,/entry:mainCRTStartup' '-Wl,/subsystem:console' tests/light_policy_test.c -o build/light_policy_test.exe
./build/light_policy_test.exe
$LASTEXITCODE
```

Exit 0 is success; another value is the failed source line. This does not
exercise ADC hardware, actual sleep/wake, MP3 playback or power sequencing.

Repeat the same command with `history_test` in place of `light_policy_test`
to check the production history scanner across 4,200 writes, sector reuse,
a torn write, logical clear and checksum rejection. It also checks playlist
progression and history numbering through 1,200, wrap on missing files,
missing track 1 and non-missing errors. The host test uses
simulated flash and a stand-in checksum. It also checks pulse encoding,
old records, PIR_WAIT and PIR_SHORT recovery.

Run the same command with `motion_test` to check immediate bright-room
playback, the five recorded lights-off readings, turning on the light
during a pulse, pulse end, stuck HIGH and ADC failure. The light test
checks the 600 mV boundary in both directions. On the board, verify that
dim motion stays silent, bright motion plays, and switching the lamp off
fades and stops playback. Also check physical rearm across sleep and USB.


### Live USB console check

Use the ESP-IDF Python environment with pyserial. Set SW1 OFF before
connecting USB, close other monitors, then use the actual board port.
Run `python tests/console_test.py COM6 --wait 180` and trigger a track
with the lamp on. Choose a wait longer than the track. The script checks
`STATS`, a complete `LOG`, `CLEAR` followed by **N**, and live `DEBUG ON`
then `DEBUG OFF` in each observed state. Check for both `playing` and
`cooldown` in the final report. Without `--wait` only the initial state
is checked. The script never confirms a clear.

### Board verification

To verify schematic and PCB net agreement, first export with KiCad 10:

```powershell
kicad-cli sch export netlist resources/schematics/schematics.kicad_sch --format kicadxml -o build/v2-light.net
& 'C:/Program Files/KiCad/10.0/bin/python.exe' tests/verify_v2_nets.py
kicad-cli sch erc resources/schematics/schematics.kicad_sch --exit-code-violations -o build/v2-light-erc.rpt
```

Build active firmware in an ESP-IDF 5.3.1 environment with `idf.py build`.
Hardware acceptance/calibration is listed in `resources/V2-Light-Sensor.md`.
