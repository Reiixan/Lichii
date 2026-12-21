# Compile CPU code at startup

On x86-64 hosts, enable **CPU → Compile CPU code at startup** globally or for one game,
then restart the game. The setting is off by default. In the frontend INI, use:

```ini
[Cpu]
static_cpu\default=false
static_cpu=true
```

For a per-game override, also set `static_cpu\use_global=false`. To compare with the
ordinary JIT, set `static_cpu=false` in the same configuration and restart.

This mode compiles part of a 64-bit application's code before its first guest thread
runs. It adds startup time and memory use. It needs multicore Dynarmic with a shared
code cache. AArch32 guests, other host architectures, single-core mode, Paranoid CPU
accuracy, debugger memory checks and builds without cache sharing keep their existing
execution paths. The setting does not produce a standalone executable or a disk cache.

## What gets compiled

The loader registers the final address and original byte length of each protected
NSO or NRO text segment. ExeFS names come from loader slots, not filenames or load
order. The first module can be `rtld` rather than `main`. After mapping and patching,
`KProcess::Run` checks the RX mapping and reads the text, excluding page padding,
gaps, read-only data and writable data. It skips segments over 512 MiB and processes
one snapshot at a time.

The planner starts at the module entry, follows direct branches, conditional paths
and call continuations, then searches for function prologues across the segment.
It needs no previous run, symbols or game IDs. Discovery is heuristic: a candidate
can be unreachable, and an indirect destination can be missing. The initial limits
are 65,536 candidates for `main` or a standalone executable and 4,096 per other
module. The translator checks each instruction against mapped memory, skips blocks
that raise a translation exception or need more than 64 instructions, and stops
emitting when less than half the module's starting free code space or 2 MiB remains.

Dynarmic optimizes and emits native blocks into the same process cache that all
cores use. Block keys include the mapped PC and the initial floating-point control
state (FPCR zero). Data references still read guest memory, so runtime relocations
of data do not need a static address table. Missing destinations, different FPCR
keys, later mappings and generated code use the ordinary JIT. Changes to executable
permissions, instruction-cache invalidations and cache clears use the same eviction
and unlinking rules for both kinds of code. Evicted blocks compile on demand.

## Check a run

At `Core.ARM:Info`, search the log for `StaticCPU `. Each line ends with a JSON
record keyed by program ID, module and base. A `compiled` record can appear before
the frontend's loading message. It reports text bytes, candidates (`planned`),
emitted blocks (`compiled`), guest instructions in those blocks, native block-body
bytes and preparation time in microseconds. Overlapping blocks can contain the same
instructions. Native bytes exclude alignment, auxiliary code and cache metadata.

Periodic and shutdown `execution` records are cumulative. Use the last snapshot,
not the sum. For each module:

| Field | Meaning |
| --- | --- |
| `executed` | Distinct prepared blocks actually entered on any core, including direct links. A JIT replacement cannot earn credit. |
| `jit_compiled` | Runtime emissions whose start lies in the module, including replacements. |
| `invalidations` | Block evictions for range invalidations or fastmem recompilation in the module, not full clears. |
| `cache_clears` | Whole shared-cache clears since preparation. Do not add this across modules. |

`executed / compiled` measures how much of the prepared set ran, not the share
of execution time, total application coverage or the number of dynamic calls.
Count only `main` for ExeFS application evidence. Neither SDK execution nor a
successful boot proves that the game used its own prepared code.

## Reproduce the checks

In an x86-64 tests build:

```sh
cmake --build build --target jit_shared_cache_tests
build/bin/jit_shared_cache_tests --rng-seed 723
python3 -I tools/nx2/test_static_cpu_evidence.py
```

For the synthetic benchmark, run `[static_bench_jit]` and `[static_bench_aot]`
as separate test filters in separate processes on the same CPU, alternating order.
Compare trial 0 separately because the decoder initializes on first use. Compare
setup + preparation + first run, then warm execution. First-run compilation time
is part of that run. The out-of-module exit deliberately requires runtime translation.

For game testing, keep logs, checkpoints and the manifest local. Use the fields in
[`static_cpu_evidence.py`](../../tools/nx2/static_cpu_evidence.py) and run
`python3 -I tools/nx2/static_cpu_evidence.py matrix.json`. Use one canonical game
name across editions, a single build and a unique log for each independent boot.
Match host, settings, initial state, workload, cache condition and checkpoint to
the baseline. Verify the same running scene locally before setting `scene_verified`;
the checker cannot judge images or establish game identity from hashes alone.
For CLI logs without frontend headers the host must supply build and boot metadata.
The checker requires two static runs per game, at least one cold, with matching
baselines and nonzero `main` execution, across at least twelve distinct games
spanning both generations. It reports gaps rather than counting incomplete runs.
