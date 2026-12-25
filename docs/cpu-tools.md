# CPU tools: measuring and reducing the CPU load of a plugin

Firmware built from this branch has extra console commands for measuring modules on the hardware. They are made to
be used by a script (or an AI coding agent) that builds a plugin, installs it over USB, measures it, and repeats.

`tools/cpu_tools/mm.py` runs them from a computer. It only needs Python 3 and, for profiling, `arm-none-eabi-addr2line`.

## Setup

On the MetaModule, in Preferences > USB: set **USB Mode** to `Auto` or `Device Only`, **Device Mode** to `MIDI`, and
enable **Developer Mode**. Save, then connect the USB-C jack to the computer.

```
tools/cpu_tools/mm.py run info
```

If there's more than one serial port, choose one with `--port` or the `MM_PORT` environment variable.
Close any terminal program that has the console open: only one program can read it.

## Workflow

Before changing any code, record how the module sounds and what it costs:

```
MM=tools/cpu_tools/mm.py
$MM install MyPlugin.mmplugin
$MM run params MyBrand:MyModule
$MM bench MyBrand:MyModule in=audio
$MM render MyBrand:MyModule in=audio n=4800 -o before.txt
$MM prof MyBrand:MyModule in=audio --elf build/MyPlugin-debug.so --fw-symbols firmware-symbols.txt
```

Then for each change: build, `install`, `bench`, `render -o after.txt`, and `compare before.txt after.txt`.
Keep the change only if `cycles avg` went down and `compare` passes.

- Do this for more than one setting: different `in=` signals, and the param values that turn on the expensive features.
- `render` and `hash` only repeat exactly if the module does. Render the *unchanged* plugin twice first. If those
  two differ (random numbers other than `rack::random`, threads, uninitialized memory), `compare` can't be used as is.
- `bench` gives the module a core and its caches to itself. Finish by checking a real patch: `$MM install test.yml`,
  then `$MM run cpu 5`.
- If the MetaModule stops answering, use `$MM reboot`. Plugins that were installed over USB are gone after that.
- The module's constants and default params matter: `bench` starts from the default params, not the ones in your patch.
  Use `#ID` in place of `Brand:Module` to copy the params and state of a module in the playing patch.

## Commands

These can be typed into the console as well, or run with `mm.py run`. Output is made of `key=value` pairs. Each
command except `reboot` ends with `#done ok` or `#done error`.

| Command | What it does |
| --- | --- |
| `tools` | List these commands |
| `info` | Firmware version, sample rate, block size, and measured CPU clock |
| `cpu [secs]` | Measure the playing patch: average and worst block, overruns, and the load of every module |
| `bench Brand:Module [opts]` | Run one module by itself and count its cycles, instructions, cache misses, and branch misses |
| `prof Brand:Module [opts]` | Sample which instruction the module is executing, about 10000 times per second |
| `render Brand:Module [opts]` | Print the module's output samples, as hex floats |
| `params Brand:Module` or `#ID` | List params (with defaults, and values if it's in the patch) and jacks |
| `set ID PARAM VALUE` | Set a param (0 to 1) of a module in the playing patch. Not saved in the patch |
| `balance [auto\|0,1,...]` | Show or set which core runs each module. `auto` tries several ways and keeps the best |
| `audio [HZ BLOCKSIZE]` | Show or set the sample rate and block size, until restarted |
| `play`, `stop` | Start or stop the patch, e.g. after it overloaded the CPU |
| `list [Brand]` | List brands, or the modules of a brand |
| `plugins` | Loaded plugins and the address they're at |
| `mem` | Memory usage |
| `reboot` | Restart. Handled by a separate processor, so it works when a plugin has crashed or hung. Don't use it during a firmware update |

Options of `bench`, `prof`, and `render`:

| Option | Meaning |
| --- | --- |
| `in=audio` | What to feed the inputs: `none` (unpatched), `zero`, `lfo` (2-10Hz), `audio` (400-6000Hz), `poly` (audio on every channel). Default: `audio` |
| `ins=0,2` | Only patch these input jacks. Default: all |
| `outs=1` | Only patch these output jacks, or `none`. Default: all |
| `p3=0.5` | Set param 3 to 0.5 (range is 0 to 1). Can be repeated |
| `pall=0.25` | Set all params |
| `n=8192` | Number of frames to measure, up to 65536 |
| `warm=12000` | Number of frames to run first |
| `sr=48000` | Sample rate. Default: the current setting |
| `secs=2` | How long to profile, up to 20 |

The patch is stopped during these three, and started again afterwards.

### Reading the results

- `load` is percent of one core. In `cpu`, the whole patch overloads when `patch load` gets near 100.
- `cycles p99` and `max` show spikes. `worst_block` is the load of the slowest 64 consecutive frames: a module that does all
  its work every N frames has a much higher `worst_block` than `avg`.
- `events` are per frame. Many `l1d_miss` or `l2_miss` point to memory access as the problem, not calculations.
- `events unavailable` means the chip doesn't permit counting them. Cycles are still right.
- In `cpu`, cores are 0 (audio) and 1 (audio and GUI).
- `prof` shows a likely caller of firmware functions such as `sinf`. That's only a hint: it's taken from the link
  register, which is only reliable in functions that don't call others.

## Timing part of a module

The cycle counter is always running with this firmware, so a plugin can read it directly:

```c++
static inline uint32_t cycles() {
	uint32_t c;
	asm volatile("isb \n mrc p15, 0, %0, c9, c13, 0" : "=r"(c));
	return c;
}
```

Add up the differences, and `printf()` the total every few thousand frames, not every frame. Each core has its own
counter, so only subtract values read during the same `process()` call. Remove this before release: with other firmware
the counter might not be running.

## Crashes

When a plugin crashes, the console shows its address, for example
`[abort] data abort: pc 0xc1234568 addr 0x0 fsr 0x5`. Subtract the plugin's `base` (from `mm.py run plugins`, before the crash),
and look up the result with `arm-none-eabi-addr2line -Cfie MyPlugin-debug.so`. A crash during `bench`, `prof`, or `render` is
usually caught, and the MetaModule keeps running. Reboot anyway before trusting any more measurements.

## Building the firmware

```
cd firmware
cmake --fresh --preset full -G Ninja -DLOG_LEVEL=INFO -DSUPPRESS_HIL_MESSAGES=ON
cmake --build --preset full
arm-none-eabi-nm -n -C build/mp1corea7/medium/main.elf > firmware-symbols.txt
```

`LOG_LEVEL=INFO` makes the console show why a plugin failed to install.
