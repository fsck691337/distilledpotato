# distilledpotato

Patches for [VODKA](https://github.com/skuza-oss/vodka) v0.7.5 on Linux (Proton, NVIDIA, 10 GB of card memory), and the scripts that build, run and measure it.

![Performance](docs/performance.svg)

Reference PC: RTX 3080 10 GB, Core i7-11700F, 128 GB of RAM, Arch Linux, the driver in `driver/`. Series X profile at a locked 30, frame generation off: 4K from 1616x912 by DLSS, ray tracing on, textures two levels down.
The card ran at 73% and about 213 W, with a peak of 9.2 GB of its memory; the title took 9 CPU threads and 19.6 GB of RAM at most.
Two scripted 4-minute runs, warm shader cache. The first 5 seconds after loading are left out: they run at 24 to 25 FPS with one freeze of about 0.6 s. Scene cuts still make single frames of about 100 to 137 ms. Percentiles are averages of the 5-second windows' own.

Frame generation doubles the frames shown: the Series S profile has it on, 30 made and 60 shown. It is off on Series X, where it has crashed.

Open this folder in Claude Code and ask it to set things up: `CLAUDE.md` has the steps. Provide your legal ROM at `~/Games/rom`.

- `series`: the patches in order, with a line on each; every one applies on v0.7.5 after those before it
- `bin/vodka-update`: builds the tag with the series, in RAM and without network
- `driver/`: patches for [nvdriver](https://github.com/nvdriver/nvdriver), the open NVIDIA kernel driver it is played on; `bin/driver-update` builds it
- `bin/vodka-play`: the game alone on the card: that driver and a bare KWin session for as long as it runs, then the desktop again
- `bin/vodka-run`: starts a build under Proton with the play settings, on whatever driver and desktop are there
- `bin/vodka-bench`, `bin/bench-stats.py`, `bin/warm-frames.py`: one measured run, its figures, and what its long frames hold
- `bin/perf-card.py`: the card above, from your own `vodka-bench` runs
- `tools/rmspill`: puts chosen blocks of the NVIDIA driver's card memory in system memory
- `tools/vkmemlog`, `tools/gpuheat`: log what the card's memory holds and which parts of it are used
