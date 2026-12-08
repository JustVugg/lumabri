# Build inputs are not model caches

## Supported upstream baseline

Household CI and candidate packages use Colibri **v2.1.0**, commit
`704a3f68184b78367a04cb5526e428dc2f90f05b`. Use this same revision for local
builds. Lumabri never edits the source checkout; compatibility and resident
preparation hooks are applied to its bounded build copy.

The build checks it first: `tools/prepare_engine_source.py --check-version`
reads the version the engine declares in `c/version.py` and, in a Git
checkout of Colibri, its commit. Another release or commit stops the build
before any patch is applied, with the command that gets v2.1.0. An archive
without Git metadata is judged by its version alone. `make ... ENGINE_CHECK=off`
(or `ENGINE_CHECK=off` in the environment of `tools/build_windows_segment.py`)
skips the check, for porting Lumabri to a newer engine; the anchors then say
what moved.

This upstream release has eight paired Edge/Segment adapters. Lumabri adds its
own [resident V4.1 adapter](DEEPSEEK_V41.md); it must not be mapped to V4.
The parity gate checks the upstream headers, owned extension registry and exact
aliases, not a hardcoded adapter count. A future upstream V4.1 adapter requires
deliberate revalidation instead of duplicate registration.

The Qwen3.6 planar-int4, qpack, GGUF and device runners retain upstream execution.
The Expert hook only delegates its compatible CPU path, excluding variants
with post-expert normalization. OLMoE keeps batched local prefill; an approved
Hybrid route still handles every delegated row through the checked hook.
DeepSeek V4's routing diagnostic and zero-initialized expert leases are preserved;
remote delegation stays before prefetch and loader startup.

OLMoE and Qwen keep F32 KV in the generated Lumabri build. Upstream's new F16
defaults must not silently change an existing numeric class, snapshot layout or
memory contract. The new source/build identity invalidates prior calibrations.

Exact aliases now include Mistral Large 4 and the expanded Qwen engine families.
Recognition does not enable resident admission. Qwen variants, Muse and Mistral
GGUF have their own inspected memory/layout contracts; other architectures and
formats need separate contracts. Standalone CUDA/Vulkan improvements do not
automatically enable distributed execution.
The shipped upstream Edge/Segment library remains CPU-only.

`tests/integration/engine_patch_test.py --engine /path/to/colibri/c` checks
these boundaries and rejects changed or ambiguous anchors. Compile and real
Segment/Hybrid integration tests remain required; anchor tests alone cannot
certify inference. Existing speed calibrations are not transferable to the
new source/build identity.

## Bounded preparation

The household build used to copy the entire configured Colibri `c` directory
before patching its generated build copy. A local checkout can also contain
large converted checkpoints, tiny fixtures, virtual environments and previous
builds. Copying all of those into every Lumabri worktree was unnecessary and
could consume substantial disk space before compilation even started.

`tools/prepare_engine_source.py` now copies only recognized source/build files
and source notices. It works with a source archive without Git metadata. Model
weights, tokenizer/config JSON, binaries, object archives and common generated
directories are excluded. No checkpoint payload is read or downloaded by this
preparation step. Test fixtures belong in explicit test directories, not in the
generated engine source copy.

Preparation is bounded to 256 MiB of source inputs and 100,000 directory entries.
The current pinned archive is well below these limits. Missing required headers,
source symlinks/special files, overlapping paths and unsafe destinations fail
with an explanation rather than producing a partial engine tree.

A new copy is prepared in a sibling temporary directory before replacing the
previous generated copy. Copying failure preserves the old tree; publication
failure attempts to restore it. Replacement requires a build ownership marker.
For upgrades, only the exact historical `build/segment-hybrid-colibri` directory
with its `.prepared` marker and runtime headers is recognized as an older owned
copy. Its redundant files are removed on replacement, not the original Colibri
files or checkpoints. An arbitrary destination is never recursively erased.

Colibri itself stays unchanged. The existing Lumabri hooks are applied only to
the generated build copy, as before. This is build-storage hygiene, not automatic
eviction or a quota for runtime model caches.

## Incremental builds track every copied input

`build/segment-sources` records a SHA-256 fingerprint of the same bounded source
set used by preparation. Names, contents and copied permission bits participate;
adding, removing or changing an adapter, header or build script invalidates the
generated tree and therefore its archive and linked Segment binaries. This
replaces the historical dependency list of six model C files, which omitted
GLM5.3, Qwen3.8 and headers. Edits with a preserved mtime are still detected.

An unchanged fingerprint preserves the stamp's mtime and does not force another
copy or compilation. Build options still have their separate stamp. Weights,
tokenizer JSON and generated outputs neither enter this hash nor trigger a
rebuild. Computing it reads only the source inputs (about 23 MB at the pin),
never a model checkpoint. Invalid source inputs fail the build before the old
stamp or prepared tree is replaced. This does not make the upstream checkout
transactional: do not edit it concurrently with compilation.
