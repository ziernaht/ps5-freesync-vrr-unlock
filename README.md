# ps5-freesync-vrr-unlock

[![Ko-fi](https://img.shields.io/badge/Ko--fi-support%20me-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/nicksworks)

**VRR on PS5 for FreeSync monitors over HDMI 2.0(b)**, plus firmware 5.00 and older (no VRR option). With LFC
(low framerate compensation) for smooth, flicker-free low fps.

The PS5 has FreeSync built in, Sony just keeps it off :P This switches it on. Memory only: nothing in system settings
or files changes, and a reboot undoes it.

## How to use

1. Jailbreak.
2. Send `vrr-on.elf` (from [Releases](../../releases/latest)) to port 9021.
3. FW 5.02+: if VRR doesn't kick in, set Settings > Screen and Video > Video Output > VRR to Automatic (once).
4. Launch your game.

You'll get "VRR on (FreeSync 48-165 Hz)" or similar. Lasts until reboot; add it to your autoloader.

- **LFC built in**: below your display's VRR range, frames repeat evenly (30 fps → steady 60 Hz, no flicker).
  Send `vrr-on.elf` again to toggle it. Newer firmware (e.g. 13.60) has Sony's own LFC too; to use Sony's instead,
  create `/data/ps5-vrr-unlock/lfc-native`.
- **Display popup**: switching monitor, input or cable shows the new VRR range. Off: create `/data/ps5-vrr-unlock/nowatch`.

## Support

| FW | Status |
| --- | --- |
| 4.51 | Tested (FreeSync 48–165 Hz) |
| 13.60 | Tested by a user (FreeSync 60–165 Hz) |
| Others | Should work; changes nothing if it can't |

Needs FreeSync over HDMI. HDMI 2.1 VRR displays on FW 5.02+ don't need this, but may benefit from LFC.

## Troubleshooting

- **"No FreeSync or HDMI 2.1 VRR"**: turn FreeSync on in the monitor's menu (some HDMI inputs lack it), send again.
- **No VRR in game**: restart the game; FW 5.02+: VRR setting on Automatic; fps must be inside the HDMI FreeSync range.
- **Flicker at low fps**: see `/data/vrr-lfcd.txt`.
- **"Could not apply"**: see `/data/ps5-vrr-unlock.txt`; reboot first if it says part was changed.
- **Still stuck**: send `vrr-probe.elf` (read-only) and [open an issue](../../issues/new/choose) with
  `/data/vrr-probe.txt`, your FW and monitor. Don't post the `/data/vrr-probe/` folder (Sony's code).

## Build

    PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk ./build.sh

Host tests: `tests/unit.sh`, or `tests/run.sh <folder>...` with `vrr-probe` copies.

## Credits

LFC idea from HSgod's [ViceTuner](https://github.com/HSgod/ps5-fpsunlocker-gta6).

## License

GPL-3.0, see [LICENSE](LICENSE).
