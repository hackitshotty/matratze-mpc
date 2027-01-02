# MATRATZE

**Free from N Tune Digital Records.**

![MATRATZE on the MPC screen](docs/screenshot.png)

A semi-modular paraphonic and polyphonic synthesizer for the MPC, on a "3AM SESSION" night-studio screen.

- **Voices:** 4 or 8 voice poly, or 1, 2 or 4 voice paraphonic. The lowest held note is never stolen, so the bass stays
  under dense chords. **Low Split** sends notes below the split key to a bass voice, up to 2 octaves down.
- **4 oscillators per voice:** VCO 1 (sine, triangle, saw, square), VCO 2 hard-synced with semitone and cent detune,
  VCO 3 with linear FM from VCO 1, VCO 4 with PWM from LFO 1, plus white/pink noise.
- **Saturating mixer** with **MIX DRIVE**, into **dual 24 dB ladder filters** (series, stereo or parallel) with
  resonance bass compensation, filter envelope, LFO, key tracking and audio FM.
- **Amp and filter envelopes**, VCA modes (envelope, low split, drone), a stereo **BBD delay** with ping-pong, sync bend
  and a dark mode, and an output limiter.
- **Patch cables:** the CABLES switch turns the MAIN and PATCH pages into a patched face with attenuators and a splitter.

Pages: MAIN, OSC, FLT-ENV, MOD-DLY, PATCH.

This public 1.0.0 differs from the developer's first private build only in two names: a preset and a mixer label.

Tested by the developer on an MPC Key 37 (Gen1).

## Download

All files are on the [releases page](https://github.com/hackitshotty/matratze-mpc/releases/latest):

| File | For |
|---|---|
| `MATRATZE-1.0.0-mpc-armv7.zip` | MPC standalone, Gen1 (MPC Live, Live II, One, One+, X, Key 61, Key 37) and Force |
| `MATRATZE-1.0.0-mpc-aarch64.zip` | MPC standalone, Gen2 (MPC Live III, XL, One G2, Key 37 G2). Built, not yet tested on a Gen2 unit |
| `MATRATZE-1.0.0-windows-x64.zip` | Windows: FL Studio, MPC 3 software and other VST2 hosts (64-bit) |

## Install on the MPC (standalone)

Needs MPC OS 3.10.1 or later with **Preferences > Enhancements (Beta) > External Plugin Support** turned on.

**With the OpenMPC Plugin Manager:** find MATRATZE in the catalog and install it.

**By hand:**
1. Download the zip for your MPC (armv7 for Gen1, aarch64 for Gen2) and unzip it on your computer.
2. Copy the folder `portable/RW BECKOM - VST - MATRATZE` into a folder named `VST2 Plugins` at the top of your MPC's SD card, USB drive or internal drive.
3. Restart the MPC. MATRATZE is listed under Plugin instruments with maker RW BECKOM.

## Install in FL Studio (Windows)

1. Download `MATRATZE-1.0.0-windows-x64.zip` and unzip it.
2. Copy the `.dll` into your VST plugins folder, for example `C:\VST2 Plugins\RW BECKOM\`.
3. In FL Studio open **Options > Manage plugins**, add that folder to the search paths if needed, and click **Find installed plugins**.
4. MATRATZE appears under Generators in the Plugin database. The PC version draws the same screen as the MPC.

For the MPC 3 software on the PC: **Preferences > Plug-ins**, add the same folder, then **Rescan All**.

## Build it yourself

The source is here to read. Building it needs the MPC plugin SDK (the copy that comes with MP Forge):
`python tools/build.py "<this folder>"`. See `LICENSE` for what you may and may not do with the code.

## Licence

Free to download and use, including in music you sell. The source can be read, but the code and artwork may not be
copied, changed, reused or reposted without written permission. Full terms: [LICENSE](LICENSE).
Third-party parts: [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

Copyright (c) 2026 Rodney Wayne Beckom / N Tune Digital Records.

Official N Tune Digital Records plugin catalog and support: https://ntunedigitalrecords.com/plugins/
