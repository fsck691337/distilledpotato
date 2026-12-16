# distilledpotato

VODKA v0.7.5 plus the patches in `series`, built here and run under Proton on Linux. Help the user set it up, run it and tune it.

## The ROM

The user provides their legal ROM at `~/Games/rom`: the folder that holds the title's executable, directly or in a `game/` folder inside it. For another place, set `LARP_GAME_EXE` to its full path. If it is not there, ask the user to provide it. Never search for one, download one, or change its files.

## The setup to copy

This is one PC's setup. Copy it as it is first, change things after it plays:

- Arch Linux, KDE Plasma on Wayland with SDDM, KWin as the only compositor while playing. VRR set to Always for the screen in Plasma's display settings: the play session uses the same KWin settings. No tearing
- RTX 3080 10 GB, `nvidia-open` and `nvidia-utils` **620.85.02**, 4K screen. Other cards are untested: `vodka-play check` says so and goes on. A 3060 has more memory and much less compute: start it at a lower `LARP_RESOLUTION`
- While playing, NVIDIA's kernel modules make way for nvdriver at the commit in `driver/BASE` with `driver/patches` on top, card firmware 580.178.04, and NVIDIA's own `nvidia-modeset` and `nvidia-drm` on it. NVIDIA's userspace stays. Nothing is installed: a reboot always brings the normal driver back
- RAM: up to 6 GiB of textures the card reads directly from system memory, and a cache of decoded texture blocks. The cache takes all but 28 GiB of the PC's memory, 32 GiB at most: full size from 60 GiB on, about 11 GiB on a 40 GB PC, and 512 MiB or less under 36 GiB. `LARP_INFLATE_CACHE_MB` sets another size. The title itself was measured at about 20 GB in short runs

## What the machine needs

- A CPU with AVX2, `/tmp` in RAM (tmpfs), Steam with Proton Experimental installed
- `clang llvm lld directx-shader-compiler bubblewrap git curl gnupg unzip gcc make python pkgconf libdrm zstd linux-headers umu-launcher cabextract xdotool bc pciutils psmisc kwin` (Arch names; `dxc` has to be `/usr/bin/dxc`)
- If the NVIDIA packages are another version, 620.85.02 is in the Arch Linux Archive. Keep the NVIDIA and kernel packages from updating on their own, or run `bin/driver-update` after each update
- `sudo` without a password, and `sudo loginctl enable-linger $USER`: `vodka-play` takes the desktop down, so nobody can type one
- Secure Boot off: the modules are not signed

Check these first and tell the user what is missing. Installing or downgrading packages, sudo rules and firmware settings are the user's decision.

## Set up

Run from this folder, in order:

```sh
git clone https://github.com/skuza-oss/vodka vodka && git -C vodka checkout v0.7.5
mkdir -p ~/Games
gcc -O2 -Wall -shared -fPIC -o tools/rmspill/rmspill.so tools/rmspill/rmspill.c -ldl -lpthread
bin/vodka-update setup        # Rust, cargo-xwin, Microsoft's CRT and SDK, into ~/Games/vodka-builder-keep
bin/vodka-update runtimes     # DLSS, Streamline, FSR and SDL3, into ~/Games/vodka-runtimes
bin/vodka-update fetch v0.7.5   # the source with the series applied; prints the <sha8> for the next line
bin/vodka-update build <sha8> # into ~/Games/Vodka.next
(cd ~/Games/Vodka.next && bash linux/setup.sh --install-compiler)
cp ~/Games/Vodka.next/d3dcompiler_47.dll ~/Games/vodka-runtimes/   # later builds take it from there
bin/vodka-update swap         # Vodka.next becomes ~/Games/Vodka
bin/driver-update             # nvdriver with driver/patches for the running kernel, into ~/Games/vodka-driver
bin/vodka-play check          # says what is still missing; changes nothing
```

- `setup` and `--install-compiler` download Microsoft files under Microsoft's licence terms: ask the user before each.
- Always name v0.7.5 in `fetch`. Without it the newest tag is taken, and the series may not apply there.
- The source is in RAM: after a reboot, run `fetch` again before `build`.
- `VODKA_CPU=<name>` before `build` makes code for one CPU (`znver4`, `rocketlake`...). The build then runs on that CPU or newer ones with the same features only. The default runs on any CPU with AVX2.
- If `build` stops, read the log it names. Do not work around a checksum that does not match.

## Run

```sh
bin/vodka-play x       # Series X profile, a locked 30, no frame generation: the one to play
bin/vodka-play         # Series S profile, 30 doubled to 60 by FSR frame generation
bin/vodka-play stop    # closes it cleanly from ssh or another console
```

- `vodka-play` closes the desktop and everything open on it. Tell the user to save their work, and start it only when they say so. If Claude runs on the same desktop, it ends too: use ssh, tmux or a text console to watch.
- If the screen stays black for more than two minutes: `bin/vodka-play stop` over ssh, else reboot. `freeze-guard` reboots the PC by itself when the kernel or the home disk hangs (`VODKA_GUARD=0` leaves it out).
- `VODKA_DRIVER=stock bin/vodka-play x` is the same session on NVIDIA's own driver. `VODKA_PROFILE=series-x bin/vodka-run` plays on the normal desktop. Use these to tell a driver fault from a game fault.
- The first start is slow: Proton sets up its prefix and the pipelines are made. Judge smoothness on a later, warm start.
- Play settings are the `play` lines in `bin/vodka-run`: 4K from 900p by DLSS, ray tracing on, textures two levels down. Any of them can be set in the environment instead, for example `LARP_RESOLUTION=2560x1440 bin/vodka-run`. Start with the resolution on a smaller screen or a slower card.
- Close the title from its own window. A killed title loses the shader cache it had open, and the next start is slow again.
- Saves are in `~/.local/share/vodka/data`. `swap` and `try` back them up to `~/.local/share/vodka-save-backups` first.
- `bin/vodka-update rollback` puts the build before the last `swap` back.

## When something is wrong

- `vodka-play` logs to `$XDG_RUNTIME_DIR/vodka-play/`: `session.log` (the driver and desktop), `dmesg.log`, `kwin.log`, `play.log` (the game). `vodka-run` logs to the terminal.
- The desktop comes straight back: read `session.log`. "still in use" names the program that holds the card; close it and try again.
- Crash at start: try `VODKA_PLAY=0 bin/vodka-run -- --console series-s`, which leaves the play settings out, then put them back a few at a time.
- `tools/rmspill` matches the driver's own requests exactly. Another driver version may match nothing: it then does nothing, and less fits on the card. `RMSPILL= bin/vodka-run` turns it off.
- `LARP_MIPS_COPY_QUEUE=0` and `LARP_MIPS_RECORD_AHEAD=0` turn off the two newest texture upload patches.
- Do not set `LARP_MIPS_LAND_MB`: it crashes the title while the world loads. Leave `LARP_ASYNC_COMPUTE` at 0.

## Measure a change

`BENCH_SCRIPT=bench/move.txt bin/vodka-bench <label> 240` plays a scripted walk and writes the figures to `~/.cache/vodka-bench/<time>-<label>/summary.txt`. The bench leaves the play settings out unless `VODKA_PLAY=1` is set. Change one thing at a time, and compare warm runs only.

## Change the patches

`series` is applied from top to bottom on v0.7.5, one `patch <file>` a line. Add a patch made with `git format-patch` at the end, then `fetch` and `build`.
