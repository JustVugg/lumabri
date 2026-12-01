# Household execution backend contract

The current household planner reserves CPU RAM, not GPU memory. Approval must
therefore request CPU execution explicitly in **both** Colibri engine opens.
`backend_mask=0` is not CPU: the public ABI defines it as the adapter's automatic
local policy, which can change independently of Lumabri's memory planner.

The approved donor launcher sets `LUMABRI_ENGINE_BACKEND=cpu`, overriding any
inherited preference. Segment and Edge pass the CPU mask before loading and
check the returned backend flags before advertising readiness. A mismatched,
missing or mixed CPU/GPU backend is refused. Initial route selection and replica
selection must satisfy the same policy; a faster GPU advert cannot override an
accepted CPU-only plan. Engine logs record the request and adapter-reported mask.
These flags are an adapter contract, not a kernel profiler or GPU speed measurement.

Low-level Segment callers retain `auto` when the variable is unset. Unsupported
values are errors, not automatic fallback. The ordinary household TUI does not
expose this internal policy as another user decision.

All pinned upstream Edge/Segment adapters support CPU execution, and the CPU
policy above stays the only memory contract: every assigned weight is resident
in RAM and the reservation a donor approves is a RAM reservation.

## CUDA acceleration of a Qwen3.6, Qwen3.8 or OLMoE range

A runtime built with `make CUDA=1` (Linux, NVIDIA toolkit at `CUDA_HOME`,
default `/usr/local/cuda`) links the engine's own CUDA expert tier into
`segment_node`. A donor that runs such a runtime computes its Qwen3.6 or
Qwen3.8 range on the card:

- the weights are loaded into RAM exactly as planned and approved, and the
  routed experts and the dense trunk of the assigned layers are also copied to
  the card, as far as its free memory allows; anything that does not fit is
  computed on the CPU from the RAM copy;
- the plan, the reservation and the approval screen do not change, and VRAM is
  not planned or reserved: it is used when free and not required;
- the CUDA runtime and driver keep host memory of their own (measured: about
  1.2 GB) and the approved RAM budget is not raised for them. A Segment whose
  range fills its budget finds that out after loading, logs `CUDA not used`
  and starts again on the CPU by itself; it loads its weights twice;
- a Qwen3.8 layer whose experts are in a format the card's kernels do not take
  is computed on the CPU, the other layers of the range on the card;
- the chat host's Edge stays on the CPU;
- the Segment logs
  `backend policy=cpu adapter_mask=0x300 (resident in RAM, computing on CUDA)`
  and keeps advertising the CPU contract it was approved for, so a household
  can mix donors with and without a card, and computers of earlier versions.
  The CPU policy accepts exactly `CPU` or `CPU | CUDA` from the adapter; any
  other backend is still refused;
- a donor's runtime identity changes when its card is switched off, so a
  speed measured with the card is not shown for a run without it.

`LUMABRI_GPU=off` in the donor's environment leaves the card untouched. A
default build contains no CUDA code and needs no toolkit; `segment_node
--backends` prints what a runtime was built with. Colibri remains unchanged:
`tools/prepare_cuda_segment.py` edits Lumabri's build copy and fails the build
if the pinned engine source no longer matches.

Measured on one computer (14 cores, one 24 GB card), real Qwen3.6 35B GGUF
(Q4_K_M), whole model on that computer: 82 ms per token on the CPU, 34 ms with
the card. The same model split between that computer (layers 11 to 40, on the
card) and a second, CPU-only computer 55 to 70 ms away (layers 0 to 11, chat
host): 192 ms per token, against 280 ms for a comparable split with both on
the CPU. Not measured: other cards, several cards, Windows.

Qwen3.8 (Flash-Next GGUF, IQ2_XS), layers 0 to 29 alone on that computer
(`build/segment-range-probe`, the same fixed rows on the CPU and on the card):
184 ms a decode row on the CPU, 44 ms with the tier (28 layers' experts and
the dense matrices on the card, one layer on the CPU). Against the engine's
exact reference (`GQ_EXACT=1`) the card's rows differ by 2.5% (RMS) and the
CPU's own fast kernels by 1.8%. No whole reply was generated with the card
for this model: on the two computers available it only fits when that range
fills the donor's budget, which leaves no room for the card's host memory.
There the Segment started again on the CPU by itself and the household
answered at about 0.56 s per token, as without a card.

`make build/segment-range-probe` builds that tool: one layer range of a real
checkpoint through the Segment interface, with fixed rows, its outputs to a
file. It lets a computer that cannot hold a whole model compare a range on
the CPU and on a card.

### The chain on the card (Qwen3.6, OLMoE)

The engine can also run a model's layers as one chain on the card: the
residual stream stays there from the first layer to the last, with one
crossing a layer instead of one a matrix. The engine's chain is written for a
whole model and ends at the lm_head; Lumabri's build copy bounds it by the
Segment's layers and leaves the head out, so a range runs as a chain and
hands its rows to the next computer as before.

- The chain keeps a conversation's newest state on the card (Qwen3.6: the
  DeltaNet state; OLMoE: the newest KV rows). It goes back to the session
  that owns it before another session runs, before a snapshot, a restore, a
  rewind or the session's end, so a Segment still serves several sessions.
- If the card is lost while it holds a session's state, that session's
  requests fail and say so. The standalone engine rebuilds the state from the
  prompt's token ids; a Segment has neither the ids nor the embedding, and
  does not invent a state.
- The chain is taken only when every matrix of the range reached the card;
  otherwise the expert tier above, or the CPU, runs the range.
- A Segment whose approved RAM budget has less than 256 MB left after loading
  starts again on the CPU: the frames keep host buffers that grow with the
  first requests.

Measured on the same computer, whole model on it, greedy decoding:

| Model | CPU | Expert tier | Chain |
| --- | --- | --- | --- |
| Qwen3.6 35B GGUF (Q4_K_M) | 82 ms per token | 34 ms | 21 ms |
| OLMoE 1B-7B GGUF (Q4_K_M) | about 30 ms | none | 7 ms |

OLMoE's chain returned the same text as the CPU for both test prompts (9 and
128 tokens). Qwen3.6's chain returned the same text as the CPU for the first
515 and 681 characters of two 200-token replies and then chose a different,
equally sensible word: the card's kernels do not round as the CPU's do, and
greedy decoding follows the first near tie. The whole test series (family
oracles, household flows with a crashed requester, drafts, snapshots) passes
with the card build on a computer with a card.

`CUDA_ARCH=portable` builds for every supported card and needs no card on the
build computer; the default, `native`, builds for the card that is present.


Limits: Qwen3.6, Qwen3.8 and OLMoE only (`qwen36`, `qwen38`, `olmoe` engines;
the other families stay on the CPU); Qwen3.8 uses the expert tier, not the
chain; Metal, HIP and Vulkan household
execution are not implemented or advertised.

Regression coverage includes strict policy parsing, rejected/mixed backend
masks, early rejection by both executables, and real two-donor generation with
an inherited GPU preference. The latter checks the CPU policy in both Segment
logs and in the actual Edge child's log, including native CI and installed paths.
