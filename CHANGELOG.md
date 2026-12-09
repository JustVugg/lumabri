# Changelog

This file follows the commits contained by each Git tag. Changes merged after
a tag stay under Unreleased until a new tag is created.

## Unreleased

- `lumabri start` over SSH prints the sign-in link. It started a browser
  on the remote computer, where nobody saw it, and then did not print the
  private link, so the page could only be entered with a token nobody had.
  On Linux without a display, or on any computer reached over SSH, it now
  opens nothing, prints the link and the `ssh -L` command that brings the
  page to the computer the person is typing on. When it does open a browser
  it says that `--no-browser` prints the link.
- A sign-in with no model says what to do. A user token made with
  `lumabri api user-add` only chats with models granted to it, and a person
  who started with it on a new computer saw "No approved resident models"
  and no way on. The page now says that `lumabri start` sets the computer up
  and prints the owner's sign-in link; the README presents `lumabri start` as
  the first step and user tokens as a way to let others chat.
- A build against a Colibri other than v2.1.0 stops at once and says which
  release to use. Before, a checkout of v2.2.0 failed deep in the build with
  `olmoe.c: local expert kernel anchors changed`. The check reads the
  version in `c/version.py` and, in a Git checkout, the commit;
  `ENGINE_CHECK=off` skips it. The README's build steps now clone v2.1.0.
## v0.9.0

- The Windows page lists the models it can offer a new computer. Its gateway
  answered `/api/v1/downloads` with `not_available_on_windows_yet`, so the
  "Get a model" card of a computer without a model had nothing to show and
  the Windows release archive failed its first-start check. It now serves the
  built-in catalogue, what of it is already in the models folder and whether
  it fits the household's memory, with `downloader_available: false`: the
  page says that this computer cannot download and that the model can be
  copied in or downloaded on another computer. Starting or cancelling a
  download still answers 501 on Windows. Pull requests now pack the Windows
  release archive and start it, as a tag does.
- A donor behind a home router can join a household over the internet without
  a VPN or forwarded ports. The donor keeps a connection of its own to the
  household's tracker; a program that cannot connect to the donor directly
  asks the tracker, and the tracker joins the two connections. Encryption and
  the donor's pinned identity are checked end to end, through the tracker,
  which carries bytes it cannot read. It is automatic and only used when a
  direct connection fails; only the household owner must be reachable. Tested
  between a server and a laptop behind a home router: pairing, request,
  approval, weight transfer and chat, with no tunnel (docs/RENDEZVOUS.md).
- The elastic household gate no longer requires both test donors to have
  prepared an engine. The planner may place the two models, the reload, the
  replica and the cold wake on one donor, as the soak gate already allows; the
  other donor then has no engine log and the gate failed on it, intermittently
  on macOS arm64 without OpenMP. It still requires five prepared engines with
  owned, locked memory across the household.
- A chat with a Qwen3.6-family or GLM model ends where the model ends its
  turn. The pinned engine's Edge adapters for these families report no end
  token, so a household chat ran to its token limit and wrote the next turn
  itself after `<|im_end|>`. Each of these Edges now collects the stop tokens
  the engine already knows (the template's terminators and the ones the
  checkpoint declares), reports the first as its end token and folds the
  others into it where it hands logits out, so any sampler ends the reply at
  any of them. Measured on the real Qwen3.6 35B GGUF: a reply that used all
  250 allowed tokens now ends after 166 with `finish_reason: stop`. The engine
  is unchanged (`tools/prepare_stop_tokens.py` edits the build copy).
- Drafts no longer slow an OLMoE Segment that computes on a CUDA card. A
  block of draft rows runs on the card in steps of up to 8 rows, the engine's
  own limit for rows it computes with a decode step's kernels, and a
  rolled-back session keeps its rows on the card instead of reading them down
  and sending them up again. Measured on the real OLMoE checkpoint: steps of
  up to 8 rows give the bytes single rows give, replies with drafts are the
  replies without them, and they take the same time; before, a reply with
  many rejected drafts took up to three times longer. `segment-range-probe`
  takes a block size to compare the two (docs/DRAFTS.md).
- A Qwen3.6 or OLMoE range runs as the engine's chain on a CUDA card. The
  engine's chain is written for a whole model; Lumabri's build copy bounds it
  by the Segment's layers and leaves the lm_head out. A conversation's state
  on the card goes back to its session before another session runs and before
  a snapshot, a restore or a rewind; a card lost with a session's state on it
  fails that session's requests instead of inventing a state. Measured on one
  computer with a 24 GB card, whole model: Qwen3.6 35B Q4_K_M 21 ms per token
  (34 ms with the expert tier, 82 ms on the CPU); OLMoE Q4_K_M 7 ms per token
  with the same text as the CPU. OLMoE had no card path before. A Segment with
  less than 256 MB of its RAM budget left after loading starts again on the
  CPU (docs/HOUSEHOLD_BACKENDS.md).
- A DeepSeek V4 GGUF range computes on its real weights in an AVX2 build. The
  pinned engine's Segment adapter opens the plain expert store, whose lookup
  reads a GGUF expert's matrices but leaves out the step the engine's other
  store runs after the same read: interleaving the rows by 16 where the expert
  is held that way, or laying MXFP4 out as the view expects. With the integer
  kernels of an AVX2 build the view then named a layout the bytes did not
  have and the first routed layer returned non-finite values. Lumabri's build
  copy now runs the engine's own step in that lookup; the engine is unchanged.
  Found by the arithmetic-mode test once the engine was compiled for
  x86-64-v3.
- The reference programs of the family tests, and the standalone DeepSeek V4
  units, are compiled with the same CPU flags as the engine library, so a
  test compares two builds of the same arithmetic. Link recipes name the math
  library, which a recent GCC no longer supplies by inlining.
- A CUDA runtime also starts the engine's expert tier for a Qwen3.8 range. A
  layer whose experts are in a format the card does not compute stays on the
  CPU instead of switching the card off for the whole range. A Segment
  whose range fills the approved RAM budget has no room for the CUDA
  runtime's own host memory: it now says so and starts again on the CPU by
  itself, where before it loaded everything and then stopped over its budget. `CUDA_ARCH=portable` builds without a card present, and CI now
  compiles and links the CUDA variant. Measured on the real Qwen3.8 GGUF,
  layers 0 to 29: 44 ms a decode row with the card against 184 ms on the CPU,
  with rows as close to the engine's exact reference as the CPU's own fast
  kernels are; no whole reply was generated with the card for this model
  (docs/HOUSEHOLD_BACKENDS.md).
- A range is reserved for its own tensors when the layer map is known. The
  guard charged every range a proportional share of the checkpoint plus 5% of
  the whole, which assumes equal layers. In a checkpoint where one layer holds
  a large table (Qwen3.8-Flash-Next: about 30 GB in one layer of 48) the other
  ranges were over-reserved by many gigabytes, and a model that fits in the
  household's memory was reported as impossible to place. With an explicit
  layer map the guard is now the described bytes plus 5%, never more than
  before; estimates without a layer map are unchanged.
- Choosing the next token no longer sorts the whole vocabulary. Sampling
  weighed and sorted every token on each step, which on a 248,000-token
  vocabulary cost more than the head projection. Only the heaviest tokens
  that already hold the nucleus mass are sorted now, and the draw is the same
  token as before for the same seed. Measured on one x86-64 computer with a
  real Qwen3.6 35B GGUF: 111 ms per token before, 80 ms after.
- The engine is compiled for x86-64-v3 (AVX2, FMA, BMI2) by default on x86-64
  Linux and Windows, as Colibri compiles its own release engines. The previous
  baseline build ran the quantized row kernels as scalar code: a real Qwen3.6
  35B GGUF decoded at 274 ms per token on one computer and at 111 ms with this
  level. A processor without these instructions gets a refusal that names the
  missing one instead of a crash. `ENGINE_CPU_FLAGS=` restores the baseline.
- OLMoE stops at the end token its checkpoint declares. The two published
  vocabularies give `<|endoftext|>` and `|||IP_ADDRESS|||` opposite ids and
  end a reply with different ones, so choosing by name let the 0125 Instruct
  GGUF print its end marker and run to the token limit. The id now comes from
  the checkpoint's `config.json`, with the names as a fallback. Checked with
  the published OLMoE-1B-7B-0125-Instruct Q4_K_M GGUF.
- A split GGUF whose first part carries only the metadata is accepted. The
  reader required tensors in every file and padding after every header, so
  published three-part checkpoints such as Qwen3.8-Flash-Next were listed as
  "GGUF import unavailable". A file without tensors is still not a checkpoint
  by itself, and the parts together must declare tensors.
- The computers of a household are always seen in the same order. The
  catalogue took them in the order the tracker listed them, which changes
  when one reconnects; a plan and its measurement name computers by position,
  so an unchanged household could show its measured speed as "stale (which
  machines changed)". They are now ordered by identity, this computer first.
- A split that crosses a slow link says so. When the longest round trip
  between the chat host and another computer of the chosen split is above
  about 25 ms, the plan's reason names that computer and the delay, and the
  API reports `slowest_link_seconds` and `slow_link`. The split is still
  planned when no single computer can hold the model.
- A donor with an NVIDIA card can compute its Qwen3.6 layers on it. Built with
  `make CUDA=1`, the Segment runtime links the engine's CUDA expert tier: the
  weights stay resident in RAM as planned and approved, and the experts and
  dense trunk of the assigned layers are also held and computed on the card
  when its memory allows. The plan and the approval do not change, households
  can mix donors with and without a card, and `LUMABRI_GPU=off` disables it.
  Measured on one computer with a real Qwen3.6 35B GGUF: 82 ms per token on
  the CPU, 34 ms with a 24 GB card. Default builds are unchanged. See
  [household backends](docs/HOUSEHOLD_BACKENDS.md).
- Placement is chosen for speed: every computer that can hold a model alone is
  a candidate, and a split is selected only when no single computer fits or
  when it is estimated at least 5% faster. Reviewing one model with no
  computer ticked lets the planner choose among all sharing computers; the
  review, the API (`speed_plan`), the terminal and `--speed-plan` show the
  estimate and the reason. Estimates come from a short machine probe, link
  probes and calibration records, and were checked on fixtures only. See
  `docs/SPEED_PLANNER.md`.
- The planner reads a released Qwen3.8 checkpoint: a `config.json` larger
  than 64 KB is read whole (the released one is 72 KB) and the n-gram table
  is accepted as FP8 shards, which is how the release stores it. A truncated
  config and an integer table are still refused.
- A computer can join a household with a short one-time code instead of the
  32-character key: `lumabri pair` and `lumabri join --code`, `/pair` and
  `/join` in the workspace, and Computers > Add a computer / I have a code on
  the page. The code only selects the base point of a password-authenticated
  exchange, the tracker allows five attempts per code, and joining with the
  full key is unchanged. The exchange is checked against the published
  CPace and RFC 9380 test vectors; see docs/PAIRING.md.
- Native Windows serves the web page. `lumabri api start|serve` runs the same
  compiled page and `/api/v1` routes on `127.0.0.1` with the same tokens and
  permissions, and `lumabri start` (now behind `START-HERE.bat`) creates the
  household, starts sharing and the page and opens the browser with the
  private sign-in link. Sign-in, chat with a prepared model, history, the
  catalogue, the computers view, preparation and donor approval work; model
  download, capacity and policy tools, allocation control, OpenAI/Anthropic
  compatible clients and repeat consent answer `not_available_on_windows_yet`
  and the page says so. Access records are owner-only files under
  `%LOCALAPPDATA%\Lumabri\api-access`.
- Standing consent: a computer can accept its own household's requests to
  load a model without a person clicking. One owner-only switch per computer
  (`lumabri consent on|off|status`, **/settings** in the terminal workspace,
  or **Computers & models** on that computer's own page); no other computer
  can set it. It replaces the click only: memory budget and reserve, household
  authentication, identity pinning, residency policy and model integrity are
  checked as before, and each automatic acceptance is recorded with requester,
  model and memory. `lumabri start` turns it on for a household it creates on
  a fresh installation and says so; existing installations stay off. Turning
  it off holds from the next request and unloads nothing. POSIX only for now.
- Preparing a model on the computer that also holds its files is several
  times faster. The donor's loader now reads blocks from the user's own
  source directory instead of pulling them through the encrypted transport on
  loopback, and SHA-256 uses the x86 SHA extensions when the CPU has them.
  The 7.4 GB OLMoE Q8_0 checkpoint on one PC went from 119.5 s to 22.7 s with
  an existing hash index. Integrity is unchanged: the local directory is only
  a hint taken from a private, same-user record, and every block is verified
  against the same authenticated per-MiB hashes as a block from a peer; a
  mismatch retires the local file and the peers serve it. Weights are still
  loaded fully into RAM and sealed before READY. Across computers, and on a
  Windows donor, nothing changes. See
  `docs/RESIDENT_RUNTIME.md#when-the-source-is-this-same-computer`.
- Drafts across the segments (off by default; `--drafts`/`LUMABRI_DRAFTS`):
  several candidate tokens cross the whole chain as one block of rows in one
  network round, and each segment discards the rows whose candidate was
  wrong. Replies are identical to decode without drafts, greedy and seeded
  sampling alike. Prompt lookup is the draft source; OLMoE and Qwen3.8
  segments support rollback (Qwen3.8 keeps one copy of its recurrent state
  per row). A chain with an older or unsupporting segment decodes as before.
  DeepSeek V4.1 is not wired; `docs/DRAFTS.md` says why and how. New
  `LMB_SEG_DRAFT` operation, `DRAFTS1` in `STAT`,
  `draft_metrics` in `segment_chat --json`, `make test-drafts`.
- Release archives: `.github/workflows/release.yml` builds one self-contained
  CPU archive for Windows x86-64, Linux x86-64 and ARM64, macOS Apple Silicon
  and Intel, on a `v*` tag or by hand. Each archive is verified, unpacked and
  started on its runner (page, sign-in, first-model offer, `service stop`), and
  a tag attaches the archives and `SHA256SUMS` to a draft release. Linux
  archives link OpenMP statically and need only glibc 2.35 and, for model
  download, the system libcurl. Linux packages now carry `SHA256SUMS` like
  macOS. The archives are unsigned. See `docs/RELEASE_ARCHIVES.md`.
- Qwen3.8's own draft head (MTP) proposes the drafts (`--drafts head|auto`)
  when the model's GGUF carries it (`nextn_predict_layers = 1`, block
  `layers`). The Edge loads the head resident, with all of its experts and
  none of the model's layers, and keeps the head's rows per conversation.
  Its proposals equal the unmodified engine's head token for token. The
  planner prices the head at the Edge whenever the file has one; a GGUF with
  a head was refused before and is now accepted. A head in a separate
  `mtp-*.gguf` or in safetensors is not read yet, and the saving on the real
  checkpoint is not measured yet.
- `lumabri start` no longer fails its first model on computers with a small
  locked-memory allowance: when no residency policy was requested, its sharing
  service locks a load whose reservation fits the allowance and otherwise
  holds the weights fully in RAM without locks, reported as "not locked" in
  the start output, donor log, service status, `lumabri doctor` and the page.
  An explicit `engine-locked` and all other commands still refuse as before.
- The sign-in that prepares a model from the page receives the inference grant
  for that allocation when it is ready, and the chat picker gains the model
  without a reload. A full grant list is reported instead of failing silently.
- Model download on request: `lumabri fetch` and a "Get a model" card on the
  local page fetch a repository snapshot or named GGUF files into the models
  folder, resumable, over verified HTTPS, checked by size and hash before the
  model becomes visible. Only models that the household's offered memory can
  hold are offered. Nothing is downloaded, prepared or loaded automatically.
  The transfer runs in the new `lumabri-fetch` helper, the only household
  program that links libcurl. See `docs/MODEL_DOWNLOAD.md`.
- Raspberry Pi: `segment_node` without `--max-rows` now clamps its 256-row
  default to the engine's batch cap instead of refusing to start (OLMoE caps
  at 128), and arm64 Pi kernels report the CPU via the `Model` line of
  `/proc/cpuinfo` instead of "unknown".
- Web workspace controls for authorized-machine replica automation: explicit
  computers and memory budget, review before applying, exact policy/route
  revisions, pause/resume/reconciliation, read-only operator visibility and
  protection from stale replies. The same service owns execution and donor
  consent; the browser neither places models itself nor creates cloud servers.
- Opt-in elastic resident replicas on explicitly authorized machines: bounded
  demand-driven preparation, exact operation receipts, live-contract publication,
  withdrawal/drain/release, and on-demand wake with stable model IDs and grants.
  Pending resources remain charged through uncertain outcomes; an operator can
  reconcile quiescent preparations without replaying offers. Native CI includes
  the real reduced-OLMoE lifecycle. This is not cloud provisioning or certified
  production capacity. See `docs/ELASTIC_REPLICAS.md`.
- Preparation status re-reads the exact operation after an unavailable keeper
  RPC, so a concurrently completed operation is not mistaken for failure.
  A timeout alone never authorizes another allocation.
- Add opt-in `engine-locked` CPU allocation residency: page-aligned owned
  buffers and retained raw tables are locked before use, with explicit
  refusal on lock failure, allocator-boundary auditing and native tests.
  Default observation and process-wide `locked` policies are unchanged.

- Segment drain/resume promptly republishes admission changes. A hosted turn
  waits cancellably for complete discovery within its configured deadline,
  before opening sessions; stale draining snapshots no longer reject it
  immediately. Residency and admission guards remain authoritative.
- An unreachable Segment CLOSE no longer terminates a healthy resident host.
  The affected conversation slot remains quarantined until retirement is
  confirmed; neither slot reuse nor host retirement can invent a clean reset.

- Chat-history saves return the document and revision committed by that
  request, even when another request updates or deletes it before the reply.
  Concurrent edits retain their revision-conflict protection.
- Browser chat keeps generation saves bound to their conversation when a
  history load completes late; deleting a conversation preserves another
  selected chat or a new draft and blocks sends to the pending deletion.
- Multi-host benchmark and production gates reject malformed token oracles,
  boolean or fractional counters, non-finite timing or throughput values, and
  mismatched model, family or mode across release reports.
- Segment routing uses lease-bound, executor-measured RUN compute costs to
  choose among sampled resident replicas during initial placement and
  recovery; optional sideband telemetry preserves discovery v1 compatibility.
- Segment pressure recovery now drains in-flight sessions through ordinary RAM
  pressure, recovery hysteresis and manual pause; only the critical RAM/swap
  floor aborts a kernel. A failed RUN can reopen the same exact-range executor
  (direct or relay) with clean-state replay, and client errors preserve the
  actual executor/transport status instead of claiming that every failure is a
  missing replica.
- Donor runtime coordination: one automatic RAM-sized compute donation per
  machine/user now covers both chat roles and `serve --join`; duplicate starts
  remain useful as storage-only peers and identify the current lease owner.
  Linux children also terminate with their parent instead of leaving resident
  Expert/Segment executors behind after a killed TUI.
- Colibri's mutable local `.coli_*` runtime state (including `.coli_usage`) is
  excluded from storage manifests, so it can no longer generate repeated
  unsigned-content rejections. Governor transitions now report the exact
  pressure reason, available/reserved RAM and resident RSS/weights.
- WSL1 memory compatibility: when `/proc/meminfo` omits `MemAvailable`,
  machine profiling, doctor, governor, Segment and resident Expert sizing now
  share a conservative reclaimable-cache fallback; native Linux values remain
  authoritative when present.
- Streaming Segment replies with live routing/prefill/decode/checkpoint/failover
  status, a fixed non-blocking input dock, slash-command autocomplete and menus
  usable during inference.
- Immediate live-turn interruption: `Ctrl-C`/`Ctrl-\\` stop the engine instead
  of queueing an exit behind inference, `Ctrl-Z` restores and reconstructs the
  dock across suspend/resume, and an exit guard restores termios after normal
  shutdown signals. Terminal recovery happens before waiting on the engine; a
  second shutdown signal provides an async-safe forced exit.
- Clean Segment gateway EOF on ordinary `/quit`, so remote sessions are closed
  instead of occupying executor slots until their lease expires; per-slice
  session capacity also has a bounded operator override.
- Stable machine names, named `/swarm`/`/hosts` topology, `/experts` call
  counters and periodic server-side host/executor/session telemetry.
- Per-source Segment-relay token bucket, concurrency cap and bounded serialized
  executor queue while caller-signed `LMB_RSEG` identities remain future work.
- Restore isolation: multi-GB restores no longer hold the node-wide session
  lock, and same-session `CLOSE` returns busy without blocking other chats.
- Automatic Segment resource governor: CPU teams are bounded per slice,
  fallback work is low priority, relay-only origins have lower session caps,
  new sessions preserve a RAM reserve and automatic startup requires spare RAM.
  **Release note:** NAT servers now start Segment slices too; they therefore use
  additional CPU/RAM unless `--no-exec` is passed.
- Segment temperature/top-p sampling through Colibri Edge logits, while
  preserving the exact greedy path at temperature zero.
- Stateful Segment relay over signed outbound tracker tunnels, including
  relay-only NAT executors and automatic direct-to-relay retry.
- Chunked opaque snapshots, transactional restore and exact-range replica
  replay after peer failure; checkpoint copies are skipped without a replica.
- End-to-end gates for all six Colibri families, relay-only serving, failover
  replay and the ordinary `lumabri serve` + `lumabri chat` path.
- Persistent endpoint TOFU and strict `LUMABRI_PEER_PINS` verification.
- Fail-closed encrypted startup, X25519 low-order rejection, bounded aggregate
  receive memory, one-buffer AEAD frames and encrypted-fd lifecycle cleanup.
- Durable tracker name-to-key bindings, channel/registration identity binding,
  per-key and per-source admission quotas.
- Constant-time invite-token comparison and hardened peer-key/sidecar files.
- Expanded RFC vectors, tamper, replay, pinning, restart, quota, memory and
  fail-closed tests.
- PR #21 token-length validation, PR #22 per-process sidecar staging and PR #24
  encrypted wire-capture test fixes were merged after v0.8.0 and therefore
  belong here, not in the v0.8.0 tag.

## v0.8.0

- Opt-in authenticated encrypted transport using ephemeral X25519, Ed25519
  handshake identities, HKDF-SHA512 and ChaCha20-Poly1305.
- Self-contained transport primitives and RFC 8439/RFC 7748 tests.

## v0.7.0

- Signed REGISTER/EREG challenge flow and per-machine Ed25519 peer identity.
- First-use name ownership, Ed25519 undefined-behaviour fixes, per-key live-name
  cap, signal-handler hardening, warm-cache integrity fixes and telemetry fix.

## v0.6.0

- Protocol v2 build/checkpoint identity, crash-safe multi-process mirror,
  accept-path bounds, continuous discovery and dense/expert prefetch boundary.
- Multi-row speculative EXEC, fixed-delay hedging, local content-addressed
  storage, manual signing-key rotation and READ/EXEC NAT relay.
- Path, manifest, SIGPIPE, build and test hardening merged in this tag range.

## v0.5.0

- P2P byte serving and remote expert execution for OLMoE, GLM, Inkling, Kimi K3
  and DeepSeek V4, with per-engine byte-identity tests.
- TUI, live swarm view, model switching, rarest-first assignments, invite
  tokens and the generated-patch engine integration model.
