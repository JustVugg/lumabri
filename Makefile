CC      ?= cc
HOSTCC  ?= cc
PYTHON  ?= python3
CFLAGS  ?= -O2 -Wall -Wextra
ENGINE  ?= ../colibri/c
# Shared headers remain in the repository root during the staged layout cleanup.
override CPPFLAGS += -I.
SIGN_DEPS = lumabri_sign.h src/crypto/lumabri_sign_core.h src/crypto/lumabri_random.h src/crypto/lumabri_identity_windows.h src/runtime/lumabri_private_file_windows.h
PROTO_DEPS = lumabri_proto.h src/protocol/lumabri_wire.h src/protocol/lumabri_socket.h
PLATFORM := $(shell uname -s)
SHIM_LIB = liblumabri.so
SHIM_FLAGS = -shared -fPIC -ldl
OMP_FLAGS = -fopenmp
OMP_LIBS =
# The engine is compiled for x86-64-v3 (AVX2, FMA, BMI2), the level Colibri
# builds its own release engines for. Without it the quantized row kernels fall
# back to scalar code and a real checkpoint decodes several times slower. The
# engine's own processor check refuses to start on a CPU without these
# instructions and says which one is missing. ENGINE_CPU_FLAGS= restores a
# baseline build; -march=native binaries must not be copied to other CPUs.
ifeq ($(shell uname -m),x86_64)
ifneq ($(PLATFORM),Darwin)
ENGINE_CPU_FLAGS ?= -march=x86-64-v3
endif
endif
ENGINE_CPU_FLAGS ?=
ifeq ($(PLATFORM),Darwin)
override CPPFLAGS += -D_DARWIN_C_SOURCE
SHIM_LIB = liblumabri.dylib
SHIM_FLAGS = -dynamiclib -fPIC
OMP_PREFIX ?= $(shell brew --prefix libomp 2>/dev/null)
ifneq ($(wildcard $(OMP_PREFIX)/include/omp.h),)
OMP_FLAGS = -Xclang -fopenmp -I$(OMP_PREFIX)/include
OMP_LIBS = -L$(OMP_PREFIX)/lib -Wl,-rpath,$(OMP_PREFIX)/lib -lomp
else
OMP_FLAGS =
endif
endif

all: tracker maintainer $(SHIM_LIB) test_shim swarm_probe lumabri lumabri-agent

build/agent_docs.h: tools/embed_agent_docs.py docs/RESIDENT_API.md docs/MODEL_PREPARATION_API.md docs/ELASTIC_REPLICAS.md docs/PORTFOLIO_POLICY.md docs/DONOR_AUTHORIZATION.md
	@mkdir -p build
	$(PYTHON) tools/embed_agent_docs.py > $@.tmp
	mv $@.tmp $@

lumabri-agent: src/control/lumabri_agent.c src/runtime/lumabri_api_json.h src/runtime/lumabri_api_http.h build/agent_docs.h
	$(CC) $(CPPFLAGS) $(CFLAGS) src/control/lumabri_agent.c -o $@ -lm

.PHONY: test-agent-control
test-agent-control: lumabri-agent lumabri
	$(PYTHON) tests/integration/agent_control_test.py

# Optional integration only; household runtimes do not acquire a curl/TLS
# dependency. libcurl >= 7.85 is required for the Kubernetes HTTPS client.
CURL_CFLAGS ?= $(shell pkg-config --cflags libcurl)
CURL_LIBS ?= $(shell pkg-config --libs libcurl)
lumabri-kube: src/control/lumabri_kube.c src/planner/lumabri_elastic_json.h src/planner/lumabri_elastic_policy.h src/runtime/lumabri_api_json.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CURL_CFLAGS) -pthread $< $(CURL_LIBS) -o $@ -lm

.PHONY: test-kubernetes
test-kubernetes: lumabri-kube
	$(PYTHON) tests/integration/kubernetes_control_test.py

# Model download helper: the only household program that links libcurl, so
# that lumabri, the tracker and the workers keep no TLS dependency. It needs
# the libcurl development files (>= 7.85). `make household FETCH_BINARY=`
# builds a household that cannot download models.
FETCH_BINARY ?= lumabri-fetch
FETCH_CURL_LIBS = $(if $(strip $(CURL_LIBS)),$(CURL_LIBS),-lcurl)
DOWNLOAD_DEPS = src/runtime/lumabri_download.h src/runtime/lumabri_api_json.h
lumabri-fetch: src/control/lumabri_fetch.c $(DOWNLOAD_DEPS) lumabri_sha.h
	@printf '#include <curl/curl.h>\n' | $(CC) $(CPPFLAGS) $(CURL_CFLAGS) -E -x c - >/dev/null 2>&1 || { \
		echo "lumabri-fetch needs the libcurl development files (Debian/Ubuntu: libcurl4-openssl-dev pkg-config)." >&2; \
		echo "Install them, or build without model download: make ... FETCH_BINARY=" >&2; exit 1; }
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CURL_CFLAGS) src/control/lumabri_fetch.c $(FETCH_CURL_LIBS) -o $@ -lm
all: $(FETCH_BINARY)

build/embed-data: tools/embed_data.c
	mkdir -p build
	$(HOSTCC) -O2 -Wall -Wextra -Werror tools/embed_data.c -o $@

build/download_assets.h: build/embed-data src/planner/download_catalogue.json src/web/download.js src/web/download.css
	build/embed-data lmb_download_catalogue_json=src/planner/download_catalogue.json \
		lmb_web_download_js=src/web/download.js lmb_web_download_css=src/web/download.css > $@.tmp
	mv $@.tmp $@
lumabri test_chat_ui test_host_session_pool test-home-monitor test-chat-history test-sanitize: build/download_assets.h $(DOWNLOAD_DEPS) src/runtime/lumabri_download_api.h

check-warnings: lumabri-agent
test: test-agent-control

lumabri test_chat_ui: src/runtime/lumabri_weight_cache.h
lumabri test_chat_ui: src/runtime/lumabri_prepare_progress.h
lumabri test_chat_ui test_memory_budget test_cluster segment_node test_calibration $(SHIM_LIB): src/runtime/lumabri_prepare_limits.h
lumabri test_chat_ui $(SHIM_LIB): src/runtime/lumabri_local_source.h
lumabri test_chat_ui test_home test_hybrid_parallel test_accum_order test_local_fallback test_verify_failover test_nat_adopt: lumabri_home_hybrid.h
test_hybrid_parallel test_accum_order test_local_fallback test_verify_failover test_nat_adopt build/segment_hybrid_bridge.o build/bench_home_hybrid: src/runtime/lumabri_hybrid_policy.h

test_weight_cache: tests/c/test_weight_cache.c src/runtime/lumabri_weight_cache.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_weight_cache.c -o $@ -lm

# Native household runtime (Colibri sources are a build-time dependency).
household: tracker maintainer $(SHIM_LIB) lumabri lumabri-agent $(FETCH_BINARY) segment_node segment_chat

lumabri segment_node segment_chat test_calibration test_chat_ui: src/planner/lumabri_link_evidence.h
lumabri test_calibration test_chat_ui test_portfolio: src/planner/lumabri_workload_facts.h
segment_node segment_chat test_backend_routes test_home_expert: engine_patches/segment_owned.h src/runtime/lumabri_v41_contract.h
segment_chat test_backend_routes: src/runtime/lumabri_serve_control.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: src/runtime/lumabri_host_protocol.h src/runtime/lumabri_host_engine.h
lumabri segment_chat test_backend_routes test_chat_ui test_home test_home_monitor test_memory_budget test_cluster: src/runtime/lumabri_session_limits.h
lumabri segment_node segment_chat test_chat_ui test_host_session_pool test-home-monitor: src/runtime/lumabri_compute_broker.h
test check-warnings: test_serve_control
test check-warnings: test_host_session_pool test_hosted_sessions test_host_drain test_node_control

test_node_control: tests/c/test_node_control.c $(PROTO_DEPS) src/runtime/lumabri_node_control.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_node_control.c -o $@ -lm
test_engine_memory: tests/c/test_engine_memory.c src/runtime/lumabri_engine_memory.c src/runtime/lumabri_engine_memory.h src/runtime/lumabri_process_memory.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_engine_memory.c src/runtime/lumabri_engine_memory.c -o $@ -lm
test_engine_memory build/engine_memory.o: src/runtime/lumabri_engine_memory_os.h
test_engine_memory_guard: tests/c/test_engine_memory_guard.c src/runtime/lumabri_engine_memory.h src/runtime/lumabri_resident_guard.h src/runtime/lumabri_process_memory.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_engine_memory_guard.c -o $@ -lm
test_memlock: tests/c/test_memlock.c src/runtime/lumabri_memlock.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_memlock.c -o $@ -lm
test check-warnings: test_engine_memory test_engine_memory_guard test_memlock
test_engine_memory build/engine_memory.o lumabri test_chat_ui segment_node segment_chat: src/runtime/lumabri_memlock.h
segment_chat: lumabri_planner.h $(wildcard planner_adapters/*.h)
test check-warnings: test_compute_broker
test check-warnings: test_portfolio
test check-warnings: test_reply_stream
lumabri test_chat_ui: src/runtime/lumabri_reply_stream.h src/runtime/lumabri_chat_format.h src/runtime/lumabri_host_client.h

test_reply_stream: tests/c/test_reply_stream.c src/runtime/lumabri_reply_stream.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_reply_stream.c -o $@ -lm

test_portfolio: tests/c/test_portfolio.c src/planner/lumabri_portfolio.h src/planner/lumabri_stage_placement.h src/planner/lumabri_resource_facts.h src/planner/lumabri_workload_facts.h lumabri_cluster.h lumabri_memory_budget.h lumabri_planner.h $(wildcard planner_adapters/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_portfolio.c -o $@ -lm

test_compute_broker: tests/c/test_compute_broker.c src/runtime/lumabri_compute_broker.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_compute_broker.c -o $@ -lm

test_serve_control: tests/c/test_serve_control.c src/runtime/lumabri_serve_control.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_serve_control.c -o $@ -lm

test_hosted_sessions: tests/c/test_hosted_sessions.c $(PROTO_DEPS) lumabri_secure.h lumabri_metrics.h src/runtime/lumabri_session_limits.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_hosted_sessions.c -o $@ -lm

test_host_session_pool: tests/c/test_host_session_pool.c lumabri src/runtime/lumabri_host_sessions.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_host_session_pool.c src/ui/lumabri_tui.c $(MACHINE_SRC) lumabri_run_gate.c -o $@ -lm

test_host_drain: tests/c/test_host_drain.c lumabri src/runtime/lumabri_host_sessions.h src/runtime/lumabri_host_control.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_host_drain.c src/ui/lumabri_tui.c $(MACHINE_SRC) lumabri_run_gate.c -o $@ -lm

.PHONY: test-rendezvous
test-rendezvous: tests/c/rendezvous_probe.c tests/integration/rendezvous_test.py src/runtime/lumabri_rendezvous.h src/protocol/lumabri_rendezvous_wire.h lumabri_proto.h tracker
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/rendezvous_probe.c -o build/tests/rendezvous-probe -lm
	$(PYTHON) tests/integration/rendezvous_test.py
test: test-rendezvous

.PHONY: test-stop-fold
test-stop-fold: tests/c/test_stop_fold.c engine_patches/stop_fold.h
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_stop_fold.c -o build/tests/stop-fold -lm
	./build/tests/stop-fold
test: test-stop-fold

.PHONY: test-runtime-probe
test-runtime-probe: tests/c/test_runtime_probe.c lumabri_runtime_probe.h src/runtime/lumabri_process_probe_windows.h src/runtime/lumabri_backend_policy.h lumabri_segment.h
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_runtime_probe.c -o build/tests/runtime-probe -lm
	./build/tests/runtime-probe
	python3 tests/integration/build_stamp_test.py


# A checkout with Colibri's additive ABI gets the transparent Segment path
# from the ordinary `make`; older/release Colibri trees keep the exact legacy
# build.  The user still runs only `lumabri serve` and `lumabri chat`.
HAVE_COLIBRI_SEGMENT := $(and $(wildcard $(ENGINE)/segment_runtime.h),\
                                  $(wildcard $(ENGINE)/edge_runtime.h))
ifneq ($(HAVE_COLIBRI_SEGMENT),)
all: segment-direct
endif

# Compile every standalone repository-owned binary under the normal warning
# set and promote warnings to errors. Engine amalgamations are checked by
# their own upstream builds, because treating their warnings as Lumabri
# regressions would make this gate depend on whichever checkout ENGINE names.
check-warnings:
	$(MAKE) -B all test_relay_exec test_swarm_fed test_key_rotation \
		test_hedge test_local_fallback test_nat_adopt test_verify_failover test_rtt_refresh test_segment_v2 test_exec2 test_accum_order test_hybrid_parallel test_residency_report test_model_family test_planner test_cluster test_memory_budget test_calibration test_metrics \
		test_segment_discovery test_swarm_detail test_relay_rate test_machine \
		test_meminfo test_process_memory test_engine_memory test_engine_memory_guard test_serve_control test_host_session_pool test_hosted_sessions test_host_drain test_node_control test_compute_broker test_compute_lease test_content_filter \
		test_scheduler test_run_gate test_inventory test_home test_chat_ui test_weight_cache test_planner_io test_portfolio test_reply_stream test_chat_store test_model_routes test_replica_admission test_replica_rank test_replay_prefix test_capacity test_portfolio_policy test_socket_transport test_secure_transport \
		test_pairing test_pairing_tracker \
		CFLAGS='$(CFLAGS) -Werror'

SECURE_DEPS = lumabri_secure.h lumabri_crypto.h src/protocol/lumabri_secure_channel.h $(SIGN_DEPS) $(PROTO_DEPS)
HOME_NET_DEPS = lumabri_home_net.h lumabri_home_discovery.h lumabri_platform.h lumabri_wakeup.h lumabri_runtime_probe.h src/runtime/lumabri_process_probe_windows.h src/runtime/lumabri_resident_plan.h
# Shared preparation/catalogue code is included by both the frontend and
# lifecycle gates. Header edits must invalidate every embedding build.
REQUESTER_SHARED_DEPS = src/planner/lumabri_catalogue_data.h src/planner/lumabri_calibration_key.h \
 src/planner/lumabri_portfolio_snapshot.h src/runtime/lumabri_joint_review.h \
 src/runtime/lumabri_home_request_plan.h src/runtime/lumabri_home_session.h \
 src/runtime/lumabri_source_inspect.h src/runtime/lumabri_source_file.h src/runtime/lumabri_weight_container.h \
 src/runtime/lumabri_calibration_codec.h src/runtime/lumabri_resident_plan_codec.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: $(REQUESTER_SHARED_DEPS)
test_calibration test_content_filter test_planner_io: src/runtime/lumabri_source_file.h src/runtime/lumabri_calibration_codec.h
MACHINE_SRC = lumabri_machine.c
MACHINE_DEPS = lumabri_machine.h $(MACHINE_SRC) src/runtime/lumabri_container_limits.h
lumabri test_chat_ui test_host_session_pool test-home-monitor test_calibration: src/planner/lumabri_turn_observation.h
lumabri tracker test_chat_ui test_inventory test_home: src/planner/lumabri_resource_facts.h src/planner/lumabri_workload_facts.h
lumabri tracker test_chat_ui test_inventory test_home test_cluster test_memory_budget test_portfolio: src/planner/lumabri_runtime_roles.h
lumabri tracker test_chat_ui test_inventory test_home test_speed_plan: src/planner/lumabri_machine_speed.h
lumabri test_chat_ui: src/runtime/lumabri_machine_probe.h src/planner/lumabri_speed_plan.h src/planner/lumabri_speed_catalogue.h
lumabri test_chat_ui: src/ui/lumabri_donor_view.h
lumabri test_chat_ui: src/ui/lumabri_home_settings.h
PLANNER_ADAPTER_DEPS = $(wildcard planner_adapters/*.h)

# Adapter contracts are included transitively by the planner. Rebuild every
# consumer when one changes, including when a new contract is introduced.
lumabri test_chat_ui test_planner test_planner_io test_cluster test_memory_budget test_calibration segment_budget_probe segment_node: $(PLANNER_ADAPTER_DEPS)
lumabri test_chat_ui: lumabri_runtime_identity.h lumabri_checkpoint_identity.h lumabri_calibration_store.h lumabri_calibration.h lumabri_stage_metrics.h src/planner/lumabri_stage_placement.h
lumabri test_chat_ui: src/planner/lumabri_catalogue_advice.h
lumabri test_chat_ui: src/planner/lumabri_portfolio.h src/planner/lumabri_portfolio_catalogue.h
lumabri test_chat_ui: src/runtime/lumabri_preload.h
lumabri test_chat_ui: src/runtime/lumabri_preparation_api.h src/runtime/lumabri_preparation_store.h src/runtime/lumabri_preparation_request.h src/runtime/lumabri_donor_approval_api.h
lumabri test_chat_ui: src/runtime/lumabri_donor_policy.h src/runtime/lumabri_donor_policy_store.h src/runtime/lumabri_donor_policy_cli.h src/runtime/lumabri_content_identity.h
lumabri test_chat_ui: src/runtime/lumabri_signed_checkpoint.h
lumabri test_chat_ui: src/runtime/lumabri_demand.h src/runtime/lumabri_demand_runtime.h
lumabri test_chat_ui: src/runtime/lumabri_service.h src/runtime/lumabri_service_windows.h src/protocol/lumabri_service_wire.h src/runtime/lumabri_service_manager.h
lumabri test_chat_ui: src/runtime/lumabri_joint_prepare.h
lumabri test_chat_ui: src/ui/lumabri_resident_ui.h
lumabri test_chat_ui: src/runtime/lumabri_resident_control.h
lumabri test_chat_ui: src/runtime/lumabri_api_compat.h src/runtime/lumabri_api_tools.h src/runtime/lumabri_api_responses.h src/runtime/lumabri_api.h src/runtime/lumabri_api_http.h src/runtime/lumabri_api_json.h src/runtime/lumabri_api_access.h src/runtime/lumabri_api_proxy.h src/runtime/lumabri_start.h
lumabri test_chat_ui test_host_session_pool test-home-monitor test_elastic_policy: src/runtime/lumabri_recovery_wait.h src/runtime/lumabri_recovery_policy.h
lumabri test_chat_ui test_host_session_pool test-home-monitor test_api_access: src/runtime/lumabri_operator_access.h src/runtime/lumabri_workspace.h
lumabri test_chat_ui test_host_session_pool test-home-monitor: src/runtime/lumabri_management.h
lumabri test_chat_ui test_host_session_pool test-home-monitor: src/runtime/lumabri_model_routes.h src/runtime/lumabri_managed_models.h src/runtime/lumabri_replica_admission.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor test_model_routes test_replica_rank: src/runtime/lumabri_route_registry.h lumabri_sha.h
lumabri test_chat_ui test_host_session_pool test-home-monitor: src/runtime/lumabri_route_evidence.h src/runtime/lumabri_route_inspect.h src/planner/lumabri_replica_rank.h src/planner/lumabri_replica_load.h src/planner/lumabri_calibration_profiles.h
lumabri test_chat_ui test_host_session_pool test-home-monitor: src/runtime/lumabri_host_control.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: src/runtime/lumabri_retirement.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: src/runtime/lumabri_retired_receipts.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: src/runtime/lumabri_allocation_lifetime.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor test_retired_receipts test_allocation_lifetime test_journal_index: src/runtime/lumabri_journal_index.h
tracker tracker_tsan test_tracker_history: src/runtime/lumabri_tracker_history.h src/runtime/lumabri_tracker_state.h src/runtime/lumabri_journal_index.h
test check-warnings: test_tracker_history
lumabri segment_node test_chat_ui test_home_expert test_host_session_pool test-home-monitor: src/runtime/lumabri_node_control.h
lumabri test_chat_ui test_host_session_pool test-home-monitor segment_chat test_segment_close: src/runtime/lumabri_request_seed.h src/runtime/lumabri_replay_prefix.h
lumabri test_chat_ui test_host_session_pool test-home-monitor: src/runtime/lumabri_chat_history.h src/runtime/lumabri_chat_store.h build/web_assets.h

build/embed-web: tools/embed_web.c
	mkdir -p build
	$(HOSTCC) -O2 -Wall -Wextra -Werror tools/embed_web.c -o $@

build/web_assets.h: build/embed-web src/web/index.html src/web/app.css src/web/app.js logo.svg src/web/capacity.js src/web/ui.js
	build/embed-web src/web/index.html src/web/app.css src/web/app.js logo.svg src/web/capacity.js src/web/ui.js > $@.tmp
	mv $@.tmp $@
lumabri segment_chat test_chat_ui: lumabri_metrics.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: src/runtime/lumabri_response_metrics.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: src/runtime/lumabri_capacity_probe.h src/runtime/lumabri_capacity_http.h src/planner/lumabri_capacity.h src/planner/lumabri_capacity_store.h
PORTFOLIO_POLICY_DEPS = src/planner/lumabri_portfolio_policy.h src/planner/lumabri_portfolio_policy_store.h src/planner/lumabri_portfolio_policy_json.h src/runtime/lumabri_portfolio_controller.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: $(PORTFOLIO_POLICY_DEPS)
ELASTIC_DEPS = src/planner/lumabri_elastic_policy.h src/planner/lumabri_elastic_store.h src/planner/lumabri_elastic_json.h src/runtime/lumabri_elastic_controller.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor: $(ELASTIC_DEPS)
test_elastic_policy: tests/c/test_elastic_policy.c $(ELASTIC_DEPS) src/runtime/lumabri_model_routes.h src/runtime/lumabri_route_registry.h src/runtime/lumabri_demand.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_elastic_policy.c -o $@ -lm
lumabri test_chat_ui: lumabri_run_gate.c lumabri_run_gate.h src/runtime/lumabri_host_sessions.h

lumabri: $(HOME_NET_DEPS) src/runtime/lumabri_probe_deadline.h lumabri.c src/ui/lumabri_tui.c src/ui/lumabri_tui.h src/ui/lumabri_visual.h src/ui/lumabri_chat_editor.h src/ui/lumabri_execution_view.h $(PROTO_DEPS) $(SIGN_DEPS) \
		lumabri_inventory.h lumabri_home.h lumabri_home_runtime.h src/ui/lumabri_home_ui.h lumabri_ready.h \
		lumabri_families.h lumabri_planner.h lumabri_cluster.h lumabri_memory_budget.h lumabri_checkpoint_inventory.h lumabri_content.h \
		lumabri_calibration.h $(SECURE_DEPS) $(MACHINE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread lumabri.c src/ui/lumabri_tui.c $(MACHINE_SRC) lumabri_run_gate.c -o $@ -lm

# ---- phase 2: peers execute experts ------------------------------------
# Both sides are built from the engine's own source so the expert math cannot
# drift between local and remote: expert_node.c includes olmoe.c, and the
# chatter is olmoe.c itself with -DLUMABRI_P2P.
P2P_CFLAGS = -O2 -fopenmp -Wall -I. -I$(ENGINE) \
             -Wno-unused-function -Wno-unused-parameter

phase2: expert_node olmoe_p2p
phase2-glm: expert_node_glm

# Which engines this colibri checkout actually has. deepseek.c in particular
# is GENERATED by colibri's tools/amalgamate_deepseek.py and is NOT in a fresh
# clone, so requiring it unconditionally breaks the build for everyone who has
# not run that generator — including anyone who only wants GLM. Everything is
# per engine anyway, so build what is there and say what was skipped.
# DeepSeek V4 ships two ways across colibri versions: current colibri has the
# unit-amalgamated deepseek_v4.c (compiled once per COLI_V4_UNIT_*, see
# Makefile.deepseek-v4.units); older trees had a single deepseek.c. Detect
# which, and count deepseek as present for either. Neither is in a stock clone
# of some other engine, so everything here is per engine: build what is there.
DS_SINGLE := $(wildcard $(ENGINE)/deepseek.c)
DS_MULTI  := $(wildcard $(ENGINE)/deepseek_v4.c)
HAVE_ENGINES := $(notdir $(basename $(wildcard $(ENGINE)/olmoe.c $(ENGINE)/colibri.c \
                 $(ENGINE)/inkling.c $(ENGINE)/kimi_k3.c $(ENGINE)/qwen36.c)))
HAVE_ENGINES += $(if $(DS_MULTI)$(DS_SINGLE),deepseek)

# Current colibri's kimi expert_apply grew two i8-activation params (zq,zsc);
# older trees took eight. The donor glue passes NULL,NULL (the float fallback,
# byte-identical) only when the source has them. Probe the exact signature tail
# so a stray zq elsewhere can't flip it. Empty on missing file or old layout.
K3_ZQ := $(shell grep -c 'const int8_t \*zq, const float \*zsc' $(ENGINE)/kimi_k3.c 2>/dev/null)
K3_ZQ_FLAG := $(if $(filter-out 0,$(K3_ZQ)),-DLMBE_K3_EXPERT_APPLY_ZQ,)
NODE_olmoe    = expert_node
NODE_colibri  = expert_node_glm
NODE_inkling  = expert_node_inkling
NODE_kimi_k3  = expert_node_kimi
NODE_deepseek = expert_node_deepseek
NODE_qwen36   = expert_node_qwen36

ENGINE_NODES    = $(foreach e,$(HAVE_ENGINES),$(NODE_$(e)))
# Both the expert node and the chatter build for either DeepSeek layout: the
# single file with a line patch, the multi-file source with an anchored one.
CHATTER_ENGINES := $(HAVE_ENGINES)
ENGINE_CHATTERS = $(foreach e,$(CHATTER_ENGINES),$(e)_p2p)
MISSING_ENGINES = $(filter-out $(HAVE_ENGINES),olmoe colibri inkling kimi_k3 deepseek qwen36)
MISSING_CHATTERS = $(filter-out $(CHATTER_ENGINES),$(HAVE_ENGINES))

# A strict distributed run must not mix engine sources or numeric build
# profiles. Hash contents only (not absolute paths), then inject the same ID
# into the chatter and expert-node build for that family. Compiler/ISA/OpenMP
# details are appended at runtime by lmb_build_profile().
ENGINE_PROFILE_DEPS := $(sort $(wildcard $(ENGINE)/*.h)) \
                       lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) lumabri_sha.h \
                       $(SECURE_DEPS)
define engine_source_id
$(shell sha256sum $(ENGINE)/$(1).c $(ENGINE_PROFILE_DEPS) \
        expert_engines/$(2).h engine_patches/$(1)-p2p.diff 2>/dev/null | \
        awk '{print $$1}' | sha256sum | cut -c1-16)
endef
SRCID_olmoe   := $(call engine_source_id,olmoe,olmoe)
SRCID_colibri := $(call engine_source_id,colibri,colibri)
SRCID_inkling := $(call engine_source_id,inkling,inkling)
SRCID_kimi_k3 := $(call engine_source_id,kimi_k3,kimi_k3)
SRCID_qwen36  := $(call engine_source_id,qwen36,qwen36)
ifneq ($(DS_MULTI),)
SRCID_deepseek := $(call engine_source_id,deepseek_v4,deepseek)
else
SRCID_deepseek := $(call engine_source_id,deepseek,deepseek)
endif

PROFILE_olmoe   = -DLMBE_ENGINE_ID='"olmoe"'      -DLMBE_SOURCE_ID='"$(SRCID_olmoe)"'   -DLMBE_EXPECT_BITS=0
PROFILE_colibri = -DLMBE_ENGINE_ID='"colibri"'    -DLMBE_SOURCE_ID='"$(SRCID_colibri)"' -DLMBE_EXPECT_BITS=8
PROFILE_inkling = -DLMBE_ENGINE_ID='"inkling"'    -DLMBE_SOURCE_ID='"$(SRCID_inkling)"' -DLMBE_EXPECT_BITS=8
PROFILE_kimi_k3 = -DLMBE_ENGINE_ID='"kimi_k3"'    -DLMBE_SOURCE_ID='"$(SRCID_kimi_k3)"' -DLMBE_EXPECT_BITS=0
PROFILE_qwen36  = -DLMBE_ENGINE_ID='"qwen36"'     -DLMBE_SOURCE_ID='"$(SRCID_qwen36)"'  -DLMBE_EXPECT_BITS=0
PROFILE_deepseek= -DLMBE_ENGINE_ID='"deepseek_v4"' -DLMBE_SOURCE_ID='"$(SRCID_deepseek)"' -DLMBE_EXPECT_BITS=0

# The src= hash is baked into every PROFILE-carrying compile, but make tracks
# the mtimes of listed prerequisites, not the hash's VALUE. A rule whose
# prerequisites miss one hashed input (the chatters lack the engine headers;
# the deepseek bridge lacks the engine entirely) kept linking an object with
# a stale hash after a colibri update — three binaries, three epochs, three
# "incompatible manifest" rejections on one machine. A stamp per engine holds
# the value: rewritten only when the value changes, so depending on it makes
# a rule follow the hash without listing every hashed file.
build/srcid_%: FORCE
	@mkdir -p build
	@v='$(SRCID_$*)'; { [ -f $@ ] && [ "$$(cat $@)" = "$$v" ]; } || printf '%s\n' "$$v" > $@
FORCE:

# every engine's peer in one go — the ones this checkout has
engines: $(ENGINE_NODES)
	@$(if $(MISSING_ENGINES),echo "  skipped (no engine source in $(ENGINE)): $(MISSING_ENGINES)",:)
	@$(if $(MISSING_CHATTERS),echo "  chatter not yet ported to this colibri layout: $(MISSING_CHATTERS) (the expert node builds; the chat-side patch is pending)",:)

# everything phase 2 needs, both sides
phase2-all: engines chatters

# One expert-node binary per engine. The body is the same file; everything
# engine-shaped lives in expert_engines/<name>.h, which pulls in the engine's
# own source so remote and local run the same kernels on the same weights.
EXPERT_DEPS = expert_node.c $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS) $(MACHINE_DEPS)

expert_node: $(EXPERT_DEPS) expert_engines/olmoe.h $(ENGINE)/olmoe.c \
             engine_patches/olmoe-p2p.diff $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_olmoe) expert_node.c $(MACHINE_SRC) -o $@ -lm -lpthread

expert_node_glm: $(EXPERT_DEPS) expert_engines/colibri.h $(ENGINE)/colibri.c \
                 engine_patches/colibri-p2p.diff $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_colibri) -DLMBE_ENGINE_HEADER='"expert_engines/colibri.h"' \
	      expert_node.c $(MACHINE_SRC) -o $@ -lm -lpthread

expert_node_inkling: $(EXPERT_DEPS) expert_engines/inkling.h $(ENGINE)/inkling.c \
                     engine_patches/inkling-p2p.diff $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_inkling) -DLMBE_ENGINE_HEADER='"expert_engines/inkling.h"' \
	      expert_node.c $(MACHINE_SRC) -o $@ -lm -lpthread

expert_node_kimi: $(EXPERT_DEPS) expert_engines/kimi_k3.h $(ENGINE)/kimi_k3.c \
                  engine_patches/kimi_k3-p2p.diff $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_kimi_k3) $(K3_ZQ_FLAG) -DLMBE_ENGINE_HEADER='"expert_engines/kimi_k3.h"' \
	      expert_node.c $(MACHINE_SRC) -o $@ -lm -lpthread

# qwen36 (Qwen3.6): olmoe dialect, experts group-scaled and int4/int8, one row
# at a time. The CUDA VRAM tier is compiled out on CPU (qwen36_tier.h supplies
# inline stubs), so nothing beside qwen36.c needs linking.
expert_node_qwen36: $(EXPERT_DEPS) expert_engines/qwen36.h $(ENGINE)/qwen36.c \
                    engine_patches/qwen36-p2p.diff $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_qwen36) -DLMBE_ENGINE_HEADER='"expert_engines/qwen36.h"' \
	      expert_node.c $(MACHINE_SRC) -o $@ -lm -lpthread

# DeepSeek V4 needs two extra things at build time.
#
# Its own -D set (upstream's expert-store sizing) has to match, or the store
# is laid out differently than the engine expects.
#
# And deepseek.c does `#undef main` halfway through — it renames a legacy
# entry point of its own — which kills the usual `#define main` trick every
# other glue relies on. So the CLI entry point is renamed textually into a
# build copy instead. One deterministic substitution, and if upstream ever
# changes that signature the copy still has a second main() and the compile
# says so rather than silently building the wrong program.
ifneq ($(DS_MULTI),)
# ---- current colibri: unit-amalgamated deepseek_v4.c --------------------
# deepseek_v4.c is compiled once per COLI_V4_UNIT_* into a separate object;
# Makefile.deepseek-v4.units lists the units that make the target binary. We
# build those, neutralise the CLI main()s (there are two, both in the stats
# unit), and link the objects with expert_node.c. The store-sizing -D set must
# match colibri's own build or the expert store lays out differently, so it is
# taken verbatim from Makefile.deepseek-v4.
DS_CFLAGS = -DCOLI_V4_MAX_PIN_SLOTS_PER_LAYER=16 -DCOLI_V4_PIN_RAMP_REQUESTS=24 \
            -DCOLI_V4_EXPERIMENTAL_DUAL_EXPERT_LOADER
DS_UNITS := $(shell awk '/^V4_TARGET_UNITS/{f=1} f{print} f&&!/\\$$/{exit}' \
              $(ENGINE)/Makefile.deepseek-v4.units 2>/dev/null | \
              grep -oE 'COLI_V4_UNIT_[A-Z0-9_]+')
DS_OBJS  := $(patsubst %,build/ds_%.o,$(DS_UNITS))
DS_UNIT_CFLAGS = -O2 $(ENGINE_CPU_FLAGS) -fopenmp -pthread -D_GNU_SOURCE -include pthread.h -I$(ENGINE) $(DS_CFLAGS)
DS_HDRS := $(wildcard $(ENGINE)/deepseek_v4*.h $(ENGINE)/deepseek_v4*.inc)

# Current colibri split the pluggable expert-store backend out of deepseek_v4.c
# into a standalone sibling TU that every V4 link now folds in
# (Makefile.deepseek-v4: V4_OBJS = target units + REGISTRY_OBJ). It is not a
# COLI_V4_UNIT_*, so deepseek_v4.c references it (coli_expert_store_backend_*)
# but our unit objects do not define it — link fails without it. Discover the
# source from colibri's own REGISTRY_OBJ so a rename follows us, and gate on the
# file existing so trees that predate the split link exactly as before. The one
# object is identical for node and chatter (no P2P, no ext header), so it is
# shared by both links.
DS_REGISTRY_OBJNAME := $(shell awk -F= '/^REGISTRY_OBJ[ \t]*=/{gsub(/[ \t]/,"",$$2);print $$2}' \
                         $(ENGINE)/Makefile.deepseek-v4 2>/dev/null)
DS_SIBLING_SRCS := $(foreach o,$(DS_REGISTRY_OBJNAME),$(wildcard $(ENGINE)/$(o:.o=.c)))
DS_SIBLING_HDRS := $(wildcard $(ENGINE)/expert_store*.h)
DS_SIBLING_OBJS := $(patsubst $(ENGINE)/%.c,build/dssib_%.o,$(DS_SIBLING_SRCS))

build/dssib_%.o: $(ENGINE)/%.c $(DS_HDRS) $(DS_SIBLING_HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(DS_UNIT_CFLAGS) -c $< -o $@

build/deepseek_v4_noentry.c: $(ENGINE)/deepseek_v4.c
	@mkdir -p build
	@awk '/^int main\(int argc, char \*\*argv\) \{/{c++; sub(/^int main/,"int coli_v4_cli_unused_main_"c)} {print}' \
	     $< > $@
	@grep -q coli_v4_cli_unused_main $@ || \
	  { echo "deepseek_v4.c: no main() to neutralise — layout changed, update the rule"; exit 1; }

build/ds_%.o: build/deepseek_v4_noentry.c $(DS_HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(DS_UNIT_CFLAGS) -D$* -c $< -o $@

expert_node_deepseek: $(EXPERT_DEPS) expert_engines/deepseek.h $(DS_OBJS) $(DS_SIBLING_OBJS) $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_deepseek) $(DS_CFLAGS) -DLMBE_DS_MULTIFILE -I$(ENGINE) \
	      -DLMBE_ENGINE_HEADER='"expert_engines/deepseek.h"' \
	      expert_node.c $(MACHINE_SRC) $(DS_OBJS) $(DS_SIBLING_OBJS) -o $@ -lm -lpthread

# The chatter: the same units WITH main (it is the CLI), patched at the three
# expert-apply sites to delegate routed experts to peers. The lumabri client
# state lives in one object (lumi_v4_bridge.o) so it is not duplicated per unit.
DS_P2P_OBJS := $(patsubst %,build/dsp2p_%.o,$(DS_UNITS))

build/deepseek_v4_p2p.c: $(ENGINE)/deepseek_v4.c engine_patches/deepseek_v4_p2p.py
	@mkdir -p build
	@python3 engine_patches/deepseek_v4_p2p.py $< $@

build/lumi_v4_bridge.o: lumi_v4_bridge.c $(ENGINE_P2P_DEPS) build/srcid_deepseek
	@mkdir -p build
	$(CC) $(CPPFLAGS) -O2 -fopenmp -pthread -I. -Wno-unused-function $(PROFILE_deepseek) $(DS_CFLAGS) \
	      -c lumi_v4_bridge.c -o $@

build/dsp2p_%.o: build/deepseek_v4_p2p.c $(DS_HDRS) lumi_v4_ext.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(DS_UNIT_CFLAGS) -I. -include lumi_v4_ext.h -DLUMABRI_P2P -DLUMIBRI_P2P -D$* -c $< -o $@

deepseek_p2p: $(DS_P2P_OBJS) build/lumi_v4_bridge.o $(DS_SIBLING_OBJS)
	$(CC) $(CPPFLAGS) -O2 -fopenmp $(DS_P2P_OBJS) build/lumi_v4_bridge.o $(DS_SIBLING_OBJS) -o $@ -lm -lpthread
else
# ---- older colibri: single generated deepseek.c -------------------------
# It undefines `main` halfway through, so the CLI entry is renamed textually
# into a build copy and the whole amalgamation is included by the glue.
DS_CFLAGS = -DCOLI_V4_MAX_PIN_SLOTS_PER_LAYER=16 -DCOLI_V4_PIN_RAMP_REQUESTS=24 \
            -DCOLI_V4_EXPERIMENTAL_BLOCK_OTHER_PROFILE \
            -DCOLI_V4_EXPERIMENTAL_DUAL_EXPERT_LOADER

build/deepseek_noentry.c: $(ENGINE)/deepseek.c
	@mkdir -p build
	@sed 's/^int main(int argc, char \*\*argv) {/int deepseek_cli_main_unused(int argc, char **argv) {/' \
	     $< > $@
	@grep -q deepseek_cli_main_unused $@ || \
	  { echo "deepseek.c: main() signature changed — update the rule"; exit 1; }

expert_node_deepseek: $(EXPERT_DEPS) expert_engines/deepseek.h build/deepseek_noentry.c \
                      engine_patches/deepseek-p2p.diff $(ENGINE_PROFILE_DEPS)
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_deepseek) $(DS_CFLAGS) -Ibuild \
	      -DLMBE_ENGINE_HEADER='"expert_engines/deepseek.h"' \
	      expert_node.c $(MACHINE_SRC) -o $@ -lm -lpthread
endif

# Regenerate the engine patches from a colibri checkout (never modifies it)
patches:
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE)

patches-check:
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --check

# ---- the chatter side: one patched engine binary per engine -------------
#
# `lumabri chat` prefers <engine>_p2p over <engine> in --engines-dir, and
# without one it runs the stock engine — which works, but phase 2 never
# engages and the chatter quietly downloads expert weights instead of asking
# peers to run them. So every engine needs its build here, not just olmoe.
#
# The engine is never modified: the patch is applied to a COPY under build/.
# A working copy that already has the patch applied is taken as-is, so an
# engine tree someone patched by hand still builds. Early OLMoE patches used
# `L.on` directly; normalize that old hook in the build copy so periodic
# discovery still runs while phase 2 is active.
#
# -DLUMIBRI_P2P: the patches predate the rename and test that macro; both
# spellings are defined so either vintage compiles.
build/%_p2p.c: $(ENGINE)/%.c engine_patches/make_patches.py engine_patches/%-p2p.diff Makefile
	@mkdir -p build
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --apply-one $*.c --out $@
	@sed -i 's/if (L\.on) {/if (lumi_layer_on(layer)) {/' $@

ENGINE_P2P_DEPS = lumabri_client.h lumibri_client.h $(PROTO_DEPS) $(SIGN_DEPS) \
                  $(SECURE_DEPS)

olmoe_p2p: build/olmoe_p2p.c $(ENGINE_P2P_DEPS) build/srcid_olmoe
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_olmoe) -DLUMABRI_P2P -DLUMIBRI_P2P $< -o $@ -lm -lpthread

colibri_p2p: build/colibri_p2p.c $(ENGINE_P2P_DEPS) build/srcid_colibri
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_colibri) -DLUMABRI_P2P -DLUMIBRI_P2P $< -o $@ -lm -lpthread

inkling_p2p: build/inkling_p2p.c $(ENGINE_P2P_DEPS) build/srcid_inkling
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_inkling) -DLUMABRI_P2P -DLUMIBRI_P2P $< -o $@ -lm -lpthread

qwen36_p2p: build/qwen36_p2p.c $(ENGINE_P2P_DEPS) build/srcid_qwen36
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_qwen36) -DLUMABRI_P2P -DLUMIBRI_P2P $< -o $@ -lm -lpthread

kimi_k3_p2p: build/kimi_k3_p2p.c $(ENGINE_P2P_DEPS) build/srcid_kimi_k3
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_kimi_k3) -DLUMABRI_P2P -DLUMIBRI_P2P $< -o $@ -lm -lpthread

# The single-file chatter rule; the multi-file one is defined near the node,
# above, so only one deepseek_p2p recipe exists for a given colibri layout.
ifeq ($(DS_MULTI),)
deepseek_p2p: build/deepseek_p2p.c $(ENGINE_P2P_DEPS) build/srcid_deepseek
	$(CC) $(CPPFLAGS) $(P2P_CFLAGS) $(PROFILE_deepseek) $(DS_CFLAGS) -DLUMABRI_P2P -DLUMIBRI_P2P $< -o $@ -lm -lpthread
endif

# what a CHATTER needs; `engines` is what a compute DONOR needs
chatters: $(ENGINE_CHATTERS)

tiny_olmoe/config.json: make_tiny_olmoe.py
	$(PYTHON) make_tiny_olmoe.py tiny_olmoe

fixture: tiny_olmoe/config.json

test-phase2: phase2 fixture
	bash ./tests/integration/phase2_test.sh

test-phase2-glm: phase2-glm
	bash ./tests/integration/phase2_glm_test.sh

test-phase2-inkling: expert_node_inkling
	bash ./tests/integration/phase2_inkling_test.sh

test-phase2-kimi: expert_node_kimi
	bash ./tests/integration/phase2_kimi_test.sh

# needs a real DeepSeek V4 model: MODEL=<dir> (no synthetic fixture, see the
# script's header for why)
test-phase2-deepseek: expert_node_deepseek
	bash ./tests/integration/phase2_deepseek_test.sh

test-phase2-qwen36: expert_node_qwen36
	bash ./tests/integration/phase2_qwen36_test.sh

# Every engine's byte-identity proof, one after the other. DeepSeek V4 has no
# synthetic fixture (see tests/integration/phase2_deepseek_test.sh), so it runs only when a real
# model is there — and says so when it is not, rather than quietly passing on
# four engines while claiming five.
test-engines: test-phase2 test-phase2-glm test-phase2-inkling test-phase2-kimi
	@if [ -f "$${MODEL:-$$HOME/deepseek_v4}/config.json" ]; then \
	    $(MAKE) --no-print-directory test-phase2-deepseek; \
	else \
	    echo; echo "── DeepSeek V4 SKIPPED: no model at $${MODEL:-$$HOME/deepseek_v4}"; \
	    echo "   it has no synthetic fixture — MODEL=<dir> make test-engines"; \
	fi

tracker: $(HOME_NET_DEPS) tracker.c lumabri_segment_discovery.c lumabri_segment_discovery.h \
		 lumabri_inventory.h lumabri_machine.h \
		 lumabri_segment.c lumabri_segment.h $(PROTO_DEPS) lumabri_sha.h \
		 $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tracker.c lumabri_segment_discovery.c \
		lumabri_segment.c -o $@

maintainer: maintainer.c src/runtime/lumabri_source_file.h src/runtime/lumabri_source_match.h $(HOME_NET_DEPS) lumabri_content.h $(PROTO_DEPS) lumabri_sha.h \
		$(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread maintainer.c -o $@ -lm

# The shim interposes libc symbols, so it must not itself be interposable
# state: -fPIC shared object, resolved via RTLD_NEXT at load time.
$(SHIM_LIB): lumashim.c src/runtime/lumabri_weight_container.h $(PROTO_DEPS) lumabri_sha.h $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread lumashim.c -o $@ $(SHIM_FLAGS) -lm

test_shim: tests/c/test_shim.c lumabri_content.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_shim.c -o $@ -lm

test_relay_exec: tests/c/test_relay_exec.c $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_relay_exec.c -o $@ -lm

test_key_rotation: tests/c/test_key_rotation.c $(SIGN_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_key_rotation.c -o $@ -lm

test_hedge: tests/c/test_hedge.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_hedge.c -o $@ -lm

swarm_rows_bench: swarm_rows_bench.c $(PROTO_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread swarm_rows_bench.c -o $@ -lm

test_exec2: tests/c/test_exec2.c $(PROTO_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_exec2.c -o $@ -lm

test_local_fallback: tests/c/test_local_fallback.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_local_fallback.c -o $@ -lm

test_accum_order: tests/c/test_accum_order.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_accum_order.c -o $@ -lm

test_residency_report: tests/c/test_residency_report.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_residency_report.c -o $@ -lm

test_model_family: tests/c/test_model_family.c lumabri_families.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_model_family.c -o $@ -lm

test_planner: tests/c/test_planner.c $(wildcard tests/c/test_planner_*.h) lumabri_planner.h lumabri_families.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_planner.c -o $@ -lm

test_planner_io: tests/c/test_planner_io.c lumabri_planner.h lumabri_families.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_planner_io.c -o $@ -lm

test_cluster: tests/c/test_cluster.c lumabri_cluster.h lumabri_memory_budget.h lumabri_planner.h lumabri_families.h lumabri_machine.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_cluster.c -o $@ -lm

test_memory_budget: tests/c/test_memory_budget.c lumabri_memory_budget.h lumabri_checkpoint_inventory.h lumabri_content.h lumabri_cluster.h lumabri_planner.h lumabri_families.h src/planner/lumabri_stage_placement.h lumabri_calibration.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_memory_budget.c -o $@ -lm

test_calibration: tests/c/test_calibration.c lumabri_calibration.h lumabri_calibration_store.h lumabri_runtime_identity.h lumabri_checkpoint_identity.h lumabri_checkpoint_inventory.h lumabri_planner.h src/planner/lumabri_stage_placement.h lumabri_cluster.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_calibration.c -o $@ -lm

test_catalogue_advice: tests/c/test_catalogue_advice.c src/planner/lumabri_catalogue_advice.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_catalogue_advice.c -o $@ -lm

test_socket_transport: tests/c/test_socket_transport.c $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function -pthread $< -o $@ -lm

test_secure_transport: tests/c/test_secure_transport.c $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function -pthread $< -o $@ -lm

test check-warnings: test_socket_transport test_secure_transport

# Pairing with a short code (docs/PAIRING.md). test_pairing is the arithmetic,
# the exchange and the tracker's limits; test_pairing_tracker embeds the
# tracker and runs the protocol over the encrypted transport.
PAIRING_DEPS = src/crypto/lumabri_elligator2.h src/crypto/lumabri_cpace.h src/protocol/lumabri_pairing_wire.h src/runtime/lumabri_pairing_registry.h
tracker tracker_tsan test_tracker_history test_pairing_tracker: $(PAIRING_DEPS) src/runtime/lumabri_pairing_tracker.h
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor test_pairing_tracker: $(PAIRING_DEPS) src/runtime/lumabri_pairing_client.h src/ui/lumabri_pairing_ui.h src/runtime/lumabri_pairing_http.h

test_pairing: tests/c/test_pairing.c $(PAIRING_DEPS) lumabri_crypto.h $(SIGN_DEPS) $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function -pthread $< -o $@ -lm

test_pairing_tracker: tests/c/test_pairing_tracker.c tracker.c lumabri_segment_discovery.c lumabri_segment.c $(SECURE_DEPS) $(HOME_NET_DEPS) $(PROTO_DEPS) lumabri_sha.h $(SIGN_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_pairing_tracker.c lumabri_segment_discovery.c lumabri_segment.c -o $@ -lm

.PHONY: test-pairing
test-pairing: test_pairing test_pairing_tracker lumabri tracker
	./test_pairing
	./test_pairing_tracker
	$(PYTHON) tests/integration/pairing_model_test.py
	$(PYTHON) tests/integration/pairing_test.py

test check-warnings: test_pairing test_pairing_tracker
test: test-pairing

# A placement chosen for speed: estimates and the choice on simulated mixed
# households. No model, no network.
SPEED_PLAN_DEPS = src/planner/lumabri_speed_plan.h src/planner/lumabri_machine_speed.h src/planner/lumabri_stage_placement.h \
	lumabri_cluster.h lumabri_memory_budget.h lumabri_planner.h lumabri_calibration.h
test_speed_plan: tests/c/test_speed_plan.c $(SPEED_PLAN_DEPS) $(wildcard planner_adapters/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_speed_plan.c -o $@ -lm

# The flow test needs one small household checkpoint under SPEED_PLAN_MODELS
# (CI copies the engine's tiny merged OLMoE there). Without it the unit test
# still runs and the skip is said out loud.
SPEED_PLAN_MODELS ?= build/home-flow-models
.PHONY: test-speed-plan
test-speed-plan: test_speed_plan lumabri tracker segment_node segment_chat $(SHIM_LIB)
	./test_speed_plan
	@if ls $(SPEED_PLAN_MODELS)/*/config.json >/dev/null 2>&1; then \
		$(PYTHON) tests/integration/speed_plan_flow_test.py --models-dir $(SPEED_PLAN_MODELS); \
	else echo "SPEED PLAN FLOW: SKIPPED (no checkpoint under $(SPEED_PLAN_MODELS))"; fi

test check-warnings: test_speed_plan
test: test-speed-plan

# Both pages in Chromium, two households on loopback. Needs Playwright.
.PHONY: test-pairing-web
test-pairing-web: lumabri tracker
	$(PYTHON) tests/integration/pairing_web_test.py

test_tcp_latency: tests/c/test_tcp_latency.c $(SECURE_DEPS) $(PROTO_DEPS) $(SIGN_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_tcp_latency.c -o $@ -lm

test_metrics: tests/c/test_metrics.c lumabri_metrics.h lumabri_stage_metrics.h src/runtime/lumabri_response_metrics.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_metrics.c -o $@ -lm

test_hybrid_parallel: tests/c/test_hybrid_parallel.c src/runtime/lumabri_q8_reference.h lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_hybrid_parallel.c -o $@ -lm


test_inventory: tests/c/test_inventory.c lumabri_inventory.h lumabri_machine.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_inventory.c -o $@ -lm

test_api_json: tests/c/test_api_json.c src/runtime/lumabri_api_json.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_api_json.c -o $@ -lm

test_api_http: tests/c/test_api_http.c src/runtime/lumabri_api_http.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_api_http.c -o $@ -lm

test_api_access: tests/c/test_api_access.c src/runtime/lumabri_api_access.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_api_access.c -o $@ -lm

# Client protocols exercise the same compiled gateway and templates.
test_api_compat: tests/c/test_api_compat.c lumabri.c lumabri $(wildcard src/runtime/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_api_compat.c src/ui/lumabri_tui.c lumabri_machine.c lumabri_run_gate.c -o $@ -lm

.PHONY: test-api test-api-gateway
test_image_prepare: tests/c/test_image_prepare.c src/runtime/lumabri_image.c src/runtime/lumabri_image.h src/vendor/stb_image.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 tests/c/test_image_prepare.c src/runtime/lumabri_image.c -o $@ -lm


test-api: test_image_prepare test_api_compat test_api_json test_api_http test_api_access test_chat_store test_model_routes test_replica_admission test_replica_rank test_replay_prefix test_capacity test_portfolio_policy test_elastic_policy test_retired_receipts test_allocation_lifetime test_journal_index
	./test_image_prepare
	./test_api_compat
	./test_api_json
	./test_api_http
	./test_api_access
	./test_chat_store
	./test_model_routes
	./test_replica_admission
	./test_replica_rank
	./test_replay_prefix
	./test_capacity
	./test_portfolio_policy
	./test_elastic_policy
	./test_retired_receipts
	./test_allocation_lifetime
	./test_journal_index

test_journal_index: tests/c/test_journal_index.c src/runtime/lumabri_journal_index.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_journal_index.c -o $@ -lm

test_tracker_history: tests/c/test_tracker_history.c tracker.c lumabri_segment_discovery.c lumabri_segment.c $(SECURE_DEPS) $(HOME_NET_DEPS) $(PROTO_DEPS) lumabri_sha.h $(SIGN_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_tracker_history.c lumabri_segment_discovery.c lumabri_segment.c -o $@ -lm

test_allocation_lifetime: tests/c/test_allocation_lifetime.c src/runtime/lumabri_allocation_lifetime.h src/runtime/lumabri_retired_receipts.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_allocation_lifetime.c -o $@ -lm

test_retired_receipts: tests/c/test_retired_receipts.c src/runtime/lumabri_retired_receipts.h src/runtime/lumabri_node_control.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_retired_receipts.c -o $@ -lm

test_portfolio_policy: tests/c/test_portfolio_policy.c $(PORTFOLIO_POLICY_DEPS) src/runtime/lumabri_model_routes.h src/runtime/lumabri_route_registry.h src/planner/lumabri_capacity.h src/planner/lumabri_capacity_store.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_portfolio_policy.c -o $@ -lm

test_capacity: tests/c/test_capacity.c src/planner/lumabri_capacity.h src/planner/lumabri_capacity_store.h lumabri_calibration_store.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_capacity.c -o $@ -lm

test_replay_prefix: tests/c/test_replay_prefix.c src/runtime/lumabri_replay_prefix.h src/runtime/lumabri_request_seed.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_replay_prefix.c -o $@ -lm

test_chat_store: tests/c/test_chat_store.c src/runtime/lumabri_chat_store.h src/runtime/lumabri_api_access.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_chat_store.c -o $@ -lm

test_model_routes: tests/c/test_model_routes.c src/runtime/lumabri_model_routes.h src/runtime/lumabri_api_access.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_model_routes.c -o $@ -lm

test_replica_admission: tests/c/test_replica_admission.c src/runtime/lumabri_replica_admission.h src/runtime/lumabri_api_access.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_replica_admission.c -o $@ -lm

test_replica_rank: tests/c/test_replica_rank.c src/planner/lumabri_replica_rank.h src/planner/lumabri_replica_load.h lumabri_inventory.h src/planner/lumabri_workload_facts.h src/planner/lumabri_calibration_profiles.h lumabri_calibration.h lumabri_calibration_store.h src/runtime/lumabri_model_routes.h $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_replica_rank.c -o $@ -lm

test: test-api

test-api-gateway: lumabri $(FETCH_BINARY) test_chat_ui test-chat-history
	./test_chat_ui api-codec
	./test_chat_ui preparation-codec
	./test_chat_ui preparation-observe
	./test_chat_ui donor-policy-codec
	./test_chat_ui elastic-json
	./test_chat_ui demand-codec
	python3 tests/integration/api_gateway_test.py
	python3 tests/integration/api_service_test.py
	python3 tests/integration/api_proxy_test.py
	python3 tests/integration/owned_engine_process_test.py
	python3 tests/integration/managed_soak_summary_test.py
	python3 tests/integration/installed_gateway_contract_test.py
	python3 tests/integration/installed_managed_contract_test.py
	python3 tests/integration/installed_fleet_contract_test.py
	python3 tests/integration/chat_history_test.py
	python3 tests/integration/start_command_test.py
	python3 tests/integration/model_download_test.py

test: test-api-gateway test-web-approval test-residency-auto test-standing-consent

# Real engines and a real checkpoint: the donor's request is declined, then
# approved, through the page's own API. About a minute and more than 2 GB of
# resident weights, so it runs with the aggregate, not with the engine-free
# gateway gate above.
.PHONY: test-web-approval
test-web-approval: lumabri segment_node segment_chat fixture
	python3 tests/integration/web_approval_test.py

# Real engines and a generated checkpoint of a few megabytes: explicit
# engine-locked still refuses under a low locked-memory allowance, and the
# automatic choice of lumabri start loads and reports "not locked".
.PHONY: test-residency-auto
test-residency-auto: lumabri segment_node segment_chat
	python3 tests/integration/residency_auto_test.py

# Real engines and the same generated checkpoint: a household created by
# lumabri start loads with no approval, records it, and asks again once its
# owner turns standing consent off.
.PHONY: test-standing-consent
test-standing-consent: lumabri segment_node segment_chat
	python3 tests/integration/standing_consent_test.py

.PHONY: test-chat-history
test-chat-history: build/web_assets.h
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_chat_history.c src/ui/lumabri_tui.c lumabri_machine.c lumabri_run_gate.c -o build/tests/chat-history -lm
	./build/tests/chat-history

test_home: tests/c/test_home.c lumabri_home.h lumabri_inventory.h lumabri_families.h $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_home.c -o $@ -lm

test_chat_ui: $(HOME_NET_DEPS) $(SECURE_DEPS) src/runtime/lumabri_probe_deadline.h tests/c/test_chat_ui.c lumabri.c src/ui/lumabri_tui.c src/ui/lumabri_tui.h src/ui/lumabri_visual.h src/ui/lumabri_chat_editor.h src/ui/lumabri_execution_view.h lumabri_home_runtime.h src/ui/lumabri_home_ui.h lumabri_ready.h lumabri_cluster.h lumabri_memory_budget.h lumabri_checkpoint_inventory.h lumabri_content.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_chat_ui.c src/ui/lumabri_tui.c lumabri_machine.c lumabri_run_gate.c -o $@ -lm

.PHONY: test-home-monitor
test-home-monitor: $(HOME_NET_DEPS) $(SECURE_DEPS) tests/c/test_home_monitor.c lumabri.c lumabri_home_runtime.h
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_home_monitor.c src/ui/lumabri_tui.c lumabri_machine.c lumabri_run_gate.c -o build/tests/home-monitor -lm
	./build/tests/home-monitor

test-ready-pipe: tests/c/test_ready_pipe.c lumabri_ready.h
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_ready_pipe.c -o build/tests/ready-pipe -lm
	./build/tests/ready-pipe
	$(CC) $(CPPFLAGS) $(CFLAGS) -DLMB_READY_PORTABLE_PIPE tests/c/test_ready_pipe.c -o build/tests/ready-pipe-portable -lm
	./build/tests/ready-pipe-portable

.PHONY: test-ready-pipe

test-home-network: tests/c/test_home_network.c $(HOME_NET_DEPS) src/ui/lumabri_visual.h
	mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_home_network.c -o build/tests/home-network -lm
	./build/tests/home-network

.PHONY: test-home-network

test-chat-ui: lumabri test_chat_ui test-ready-pipe
	./test_chat_ui home-settings
	./test_chat_ui resident-plan
	python3 tests/integration/chat_ui_test.py
	python3 tests/ui_text_test.py
	python3 tests/integration/workspace_navigation_test.py

segment_budget_probe: segment_budget_probe.c lumabri_planner.h lumabri_families.h
	$(CC) $(CPPFLAGS) $(CFLAGS) segment_budget_probe.c -o $@ -lm

test_rtt_refresh: tests/c/test_rtt_refresh.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_rtt_refresh.c -o $@ -lm

test_nat_adopt: tests/c/test_nat_adopt.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_nat_adopt.c -o $@ -lm

test_verify_failover: tests/c/test_verify_failover.c lumabri_client.h $(PROTO_DEPS) $(SIGN_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_verify_failover.c -o $@ -lm

test_segment_v2: tests/c/test_segment_v2.c lumabri_segment.c lumabri_segment.h \
		 $(PROTO_DEPS) lumabri_sha.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_segment_v2.c lumabri_segment.c -o $@ -lm

test_segment_discovery: tests/c/test_segment_discovery.c lumabri_segment_discovery.c \
		lumabri_segment_discovery.h lumabri_segment.c lumabri_segment.h \
		$(PROTO_DEPS) $(SIGN_DEPS) lumabri_sha.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_segment_discovery.c \
		lumabri_segment_discovery.c lumabri_segment.c -o $@

test_swarm_detail: tests/c/test_swarm_detail.c $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_swarm_detail.c -o $@ -lm

swarm_probe: swarm_probe.c $(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread swarm_probe.c -o $@ -lm

test_relay_rate: tests/c/test_relay_rate.c lumabri_segment.c lumabri_segment.h \
		$(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_relay_rate.c lumabri_segment.c -o $@ -lm

test_machine: tests/c/test_machine.c $(MACHINE_DEPS) $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_machine.c $(MACHINE_SRC) -o $@ -lm

.PHONY: test-container-limits
test-container-limits: build/tests/container-limits
	./build/tests/container-limits

build/tests/container-limits: tests/c/test_container_limits.c src/runtime/lumabri_container_limits.h
	@mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_container_limits.c -o $@ -lm

build/tests/probe-container-budget: tests/c/probe_container_budget.c $(MACHINE_DEPS) $(PROTO_DEPS)
	@mkdir -p build/tests
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/probe_container_budget.c $(MACHINE_SRC) -o $@ -lm

test check-warnings: test-container-limits

test_process_memory: tests/c/test_process_memory.c src/runtime/lumabri_process_memory.h src/runtime/lumabri_resident_guard.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_process_memory.c -o $@ -lm

test check-warnings: test_process_memory

test_meminfo: tests/c/test_meminfo.c $(MACHINE_DEPS) $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_meminfo.c $(MACHINE_SRC) -o $@ -lm

test_compute_lease: tests/c/test_compute_lease.c $(MACHINE_DEPS) $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_compute_lease.c $(MACHINE_SRC) -o $@ -lm

test_content_filter: tests/c/test_content_filter.c lumabri_content.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_content_filter.c -o $@ -lm

test_scheduler: tests/c/test_scheduler.c lumabri_scheduler.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_scheduler.c -o $@ -lm

test_run_gate: tests/c/test_run_gate.c lumabri_run_gate.c lumabri_run_gate.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_run_gate.c lumabri_run_gate.c -o $@ -lm

test-machine-governor: lumabri tracker swarm_probe expert_node segment_node fixture test_machine
	ENGINE=$(ENGINE) bash ./tests/integration/machine_governor_test.sh

test-doctor: all
	bash ./tests/integration/doctor_test.sh

.PHONY: test-household-doctor
test-household-doctor: household swarm_probe
	python3 tests/integration/household_doctor_test.py

SANITIZE_FLAGS = -O1 -g -Wall -Wextra -fno-omit-frame-pointer -fsanitize=address,undefined
test-sanitize: build/web_assets.h
	mkdir -p build/sanitize
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_segment_v2.c lumabri_segment.c -o build/sanitize/test_segment_v2 -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_segment_discovery.c lumabri_segment_discovery.c lumabri_segment.c -o build/sanitize/test_segment_discovery -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_run_gate.c lumabri_run_gate.c -o build/sanitize/test_run_gate -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_meminfo.c $(MACHINE_SRC) -o build/sanitize/test_meminfo -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_process_memory.c -o build/sanitize/test_process_memory -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_engine_memory.c src/runtime/lumabri_engine_memory.c -o build/sanitize/test_engine_memory -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_engine_memory_guard.c -o build/sanitize/test_engine_memory_guard -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_memlock.c -o build/sanitize/test_memlock -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_serve_control.c -o build/sanitize/test_serve_control -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_host_drain.c src/ui/lumabri_tui.c $(MACHINE_SRC) lumabri_run_gate.c -o build/sanitize/test_host_drain -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_node_control.c -o build/sanitize/test_node_control -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_retired_receipts.c -o build/sanitize/test_retired_receipts -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_allocation_lifetime.c -o build/sanitize/test_allocation_lifetime -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_journal_index.c -o build/sanitize/test_journal_index -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_tracker_history.c lumabri_segment_discovery.c lumabri_segment.c -o build/sanitize/test_tracker_history -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -Wno-unused-function -pthread tests/c/test_pairing.c -o build/sanitize/test_pairing -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_pairing_tracker.c lumabri_segment_discovery.c lumabri_segment.c -o build/sanitize/test_pairing_tracker -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_compute_broker.c -o build/sanitize/test_compute_broker -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_compute_lease.c $(MACHINE_SRC) -o build/sanitize/test_compute_lease -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_content_filter.c -o build/sanitize/test_content_filter -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_scheduler.c -o build/sanitize/test_scheduler -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_planner_io.c -o build/sanitize/test_planner_io -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_portfolio.c -o build/sanitize/test_portfolio -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_calibration.c -o build/sanitize/test_calibration -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_metrics.c -o build/sanitize/test_metrics -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_reply_stream.c -o build/sanitize/test_reply_stream -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_api_json.c -o build/sanitize/test_api_json -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_api_http.c -o build/sanitize/test_api_http -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_api_access.c -o build/sanitize/test_api_access -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_chat_store.c -o build/sanitize/test_chat_store -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_chat_history.c src/ui/lumabri_tui.c lumabri_machine.c lumabri_run_gate.c -o build/sanitize/test_chat_history -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_model_routes.c -o build/sanitize/test_model_routes -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_replica_admission.c -o build/sanitize/test_replica_admission -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_replica_rank.c -o build/sanitize/test_replica_rank -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_capacity.c -o build/sanitize/test_capacity -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_portfolio_policy.c -o build/sanitize/test_portfolio_policy -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_elastic_policy.c -o build/sanitize/test_elastic_policy -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) tests/c/test_replay_prefix.c -o build/sanitize/test_replay_prefix -lm
	$(CC) $(CPPFLAGS) $(SANITIZE_FLAGS) -pthread tests/c/test_hybrid_parallel.c -o build/sanitize/test_hybrid_parallel -lm
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_segment_v2
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_segment_discovery
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_run_gate
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_meminfo
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_process_memory
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_engine_memory
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_engine_memory_guard
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_memlock
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_serve_control
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_host_drain
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_node_control
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_retired_receipts
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_allocation_lifetime
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_journal_index
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_tracker_history
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_pairing
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_pairing_tracker
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_compute_broker
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_compute_lease
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_content_filter
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_scheduler
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_planner_io
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_portfolio
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_calibration
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_metrics
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_reply_stream
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_api_json
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_api_http
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_api_access
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_chat_store
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_chat_history
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_model_routes
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_replica_admission
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_replica_rank
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_capacity
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_portfolio_policy
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 build/sanitize/test_elastic_policy
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_replay_prefix
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 build/sanitize/test_hybrid_parallel

test-thread-sanitize:
	mkdir -p build/sanitize
	$(CC) $(CPPFLAGS) -O1 -g -Wall -Wextra -fno-omit-frame-pointer -fsanitize=thread \
		-pthread tests/c/test_run_gate.c lumabri_run_gate.c -o build/sanitize/test_run_gate_tsan
	TSAN_OPTIONS=halt_on_error=1 build/sanitize/test_run_gate_tsan

production-gate:
	bash ./production_gate.sh --engine $(ENGINE)

# ---- Segment direct data plane (requires Colibri's additive Edge ABI) ---
# `all` includes this only when both additive headers are present. A Lumabri
# checkout pointed at an older/release Colibri therefore keeps building the
# legacy product unchanged, while a matching dev checkout gets native UX.
HYBRID_ENGINE_DIR = build/segment-hybrid-colibri
COLIBRI_SEGMENT_LIB = $(HYBRID_ENGINE_DIR)/build/segment/libcolibri_segment_edge.a
HYBRID_ROOT = $(abspath .)
ENGINE_MEMORY_FLAGS = -include $(HYBRID_ROOT)/src/runtime/lumabri_engine_memory_override.h
# CUDA=1 (Linux, NVIDIA toolkit at CUDA_HOME) links the engine's CUDA expert
# tier into the Segment runtime. A Qwen3.6 range then keeps its weights in RAM
# as approved and also computes on the card. The default build has no CUDA
# code and needs no toolkit. See docs/HOUSEHOLD_BACKENDS.md.
CUDA ?= 0
CUDA_HOME ?= /usr/local/cuda
# native builds for the card in this computer; portable builds for every
# supported card and needs no card, as on a build server.
CUDA_ARCH ?= native
CUDA_ENGINE_OBJS = backend_cuda.o cuda_chain.o cu_xb.o cu_tier.o qwen36_tier.o
SEGMENT_GPU_FLAGS =
ifeq ($(CUDA),1)
SEGMENT_GPU_FLAGS = -DLMB_SEGMENT_CUDA
# The CUDA objects are the engine's own, unmodified, and stay outside the
# checked engine archive: their host allocations are device bookkeeping and
# transient staging, not resident weights, so they do not go through the
# locked allocator that the memory boundary check enforces.
COLIBRI_SEGMENT_CUDA_LIB = $(HYBRID_ENGINE_DIR)/libcolibri_segment_cuda.a
OMP_LIBS += $(COLIBRI_SEGMENT_CUDA_LIB) -L$(CUDA_HOME)/lib64 -Wl,-rpath,$(CUDA_HOME)/lib64 -lcudart -lcublasLt -lcublas -lstdc++
endif
SEGMENT_CFLAGS = $(CFLAGS) -I. -I$(ENGINE) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) $(SEGMENT_GPU_FLAGS)
SEGMENT_COMMON = segment_colibri.h src/runtime/lumabri_thread_capacity.h src/runtime/lumabri_resident.h src/runtime/lumabri_process_memory.h src/runtime/lumabri_resident_guard.h src/runtime/lumabri_backend_policy.h lumabri_segment.c lumabri_segment.h \
		lumabri_segment_discovery.c lumabri_segment_discovery.h \
		$(PROTO_DEPS) $(SIGN_DEPS) lumabri_sha.h $(SECURE_DEPS)

HYBRID_PATCH_INPUTS = tools/prepare_stop_tokens.py engine_patches/stop_fold.h tools/prepare_cuda_segment.py tools/prepare_gguf_adapters.py tools/prepare_draft_rows.py engine_patches/segment_draft.h tools/prepare_qwen38_mtp.py engine_patches/qwen38_draft_head.h src/runtime/lumabri_draft_head.h tools/prepare_qwen_variants.py tools/prepare_qwen_gguf.py engine_patches/qwen_gguf_source.h tools/prepare_resident_adapters.py engine_patches/make_patches.py \
	tools/prepare_mistral_segments.py tools/prepare_glm53_gguf.py tools/prepare_kimi_gguf.py tools/prepare_inkling_gguf.py tools/prepare_qwen38_gguf.py tools/prepare_v4_gguf.py engine_patches/mistral_boundary.h \
	engine_patches/qwen38_vision_edge.h src/runtime/lumabri_vision.h src/runtime/lumabri_image.h \
	src/runtime/lumabri_engine_memory_override.h src/runtime/lumabri_engine_memory.h \
	lumabri_home_hybrid.h src/runtime/lumabri_hybrid_policy.h src/runtime/lumabri_q8_reference.h \
	engine_patches/deepseek_v4_p2p.py $(wildcard engine_patches/*-p2p.diff) \
	lumabri_client.h lumibri_client.h lumi_v4_ext.h lumi_v4_bridge.c \
	$(PROTO_DEPS) $(SIGN_DEPS) $(SECURE_DEPS) \
	lumabri_sha.h

.PHONY: segment-options-force
segment-options-force:

# An installed libomp or changed build flags must invalidate both the runtime
# archive and its bridge, without requiring users to discover make -B.
build/segment-options: segment-options-force tools/update_build_stamp.py
	python3 tools/update_build_stamp.py $@ '$(CC)' '$(CPPFLAGS)' '$(CFLAGS)' '$(OMP_FLAGS)' '$(OMP_LIBS)' '$(abspath $(ENGINE))' '$(ENGINE_CPU_FLAGS)' '$(ENGINE_MEMORY_FLAGS)' 'CUDA=$(CUDA)' '$(CUDA_HOME)' '$(CUDA_ARCH)'

# Track every copied adapter/header/build input, including new upstream files,
# deletions and preserved-mtime edits. This reads sources only, never weights.
# ENGINE_CHECK=off builds against a Colibri other than the supported release
# (tools/prepare_engine_source.py names it); expect anchor failures.
ENGINE_CHECK ?= on
build/segment-sources: segment-options-force tools/prepare_engine_source.py tools/update_build_stamp.py
	python3 tools/prepare_engine_source.py --source '$(ENGINE)' --stamp '$@' $(if $(filter off,$(ENGINE_CHECK)),,--check-version)

$(HYBRID_ENGINE_DIR)/.prepared: Makefile build/segment-options build/segment-sources tools/prepare_engine_source.py $(HYBRID_PATCH_INPUTS)
	python3 tools/prepare_engine_source.py --source '$(ENGINE)' --output '$(HYBRID_ENGINE_DIR)'
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --apply-one colibri.c --out $(HYBRID_ENGINE_DIR)/colibri.c
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --apply-one inkling.c --out $(HYBRID_ENGINE_DIR)/inkling.c
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --apply-one kimi_k3.c --out $(HYBRID_ENGINE_DIR)/kimi_k3.c
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --apply-one olmoe.c --out $(HYBRID_ENGINE_DIR)/olmoe.c
	python3 engine_patches/make_patches.py --engine-dir $(ENGINE) --apply-one qwen36.c --out $(HYBRID_ENGINE_DIR)/qwen36.c
	python3 engine_patches/deepseek_v4_p2p.py $(ENGINE)/deepseek_v4.c $(HYBRID_ENGINE_DIR)/deepseek_v4.c
	python3 tools/prepare_resident_adapters.py --copy $(HYBRID_ENGINE_DIR)
	python3 tools/prepare_stop_tokens.py $(HYBRID_ENGINE_DIR)
	python3 tools/prepare_cuda_segment.py $(HYBRID_ENGINE_DIR)/qwen36.c
	python3 tools/prepare_cuda_segment.py $(HYBRID_ENGINE_DIR)/qwen38.c
	python3 tools/prepare_cuda_segment.py $(HYBRID_ENGINE_DIR)/olmoe.c
	touch $@

build/segment_hybrid_bridge.o: build/segment-options lumi_v4_bridge.c $(HYBRID_PATCH_INPUTS)
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread -I. -I$(ENGINE) -c lumi_v4_bridge.c -o $@

build/engine_memory.o: src/runtime/lumabri_engine_memory.c src/runtime/lumabri_engine_memory.h build/segment-options
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -c src/runtime/lumabri_engine_memory.c -o $@

build/v41_adapter.o: engine_patches/v41_adapter.c engine_patches/v41_adapter.h engine_patches/v41_boundary.h engine_patches/v41_lifecycle.h src/runtime/lumabri_v41_contract.h lumabri_planner.h $(wildcard planner_adapters/*.h) build/v41_range_core.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) -O2 $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread -I. -Ibuild -I$(ENGINE) -c engine_patches/v41_adapter.c -o $@

build/image.o: src/runtime/lumabri_image.c src/runtime/lumabri_image.h src/vendor/stb_image.h build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_MEMORY_FLAGS) -c $< -o $@
build/vision.o: src/runtime/lumabri_vision.c src/runtime/lumabri_vision.h src/runtime/lumabri_media.h src/runtime/lumabri_image.h build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_MEMORY_FLAGS) -c $< -o $@
build/draft_head.o: src/runtime/lumabri_draft_head.c src/runtime/lumabri_draft_head.h build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_MEMORY_FLAGS) -I. -c $< -o $@

$(COLIBRI_SEGMENT_LIB): $(HYBRID_ENGINE_DIR)/.prepared build/segment_hybrid_bridge.o build/v41_adapter.o build/engine_memory.o build/image.o build/vision.o build/draft_head.o tools/check_engine_memory.py
	env -u MAKEFLAGS $(MAKE) -C $(HYBRID_ENGINE_DIR) MAKEOVERRIDES= \
		COLI_V4_SUPPORTED=1 CC='$(CC)' \
		CFLAGS='-O2 $(ENGINE_CPU_FLAGS) $(CPPFLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread -I$(HYBRID_ROOT) -include $(HYBRID_ROOT)/lumi_v4_ext.h -DLUMABRI_P2P -DLUMIBRI_P2P' \
		segment-edge-library
ifeq ($(CUDA),1)
	env -u MAKEFLAGS $(MAKE) -C $(HYBRID_ENGINE_DIR) MAKEOVERRIDES= CUDA=1 CUDA_HOME='$(CUDA_HOME)' CUDA_ARCH='$(CUDA_ARCH)' \
		NVCC='$(CUDA_HOME)/bin/nvcc' $(CUDA_ENGINE_OBJS)
	cd $(HYBRID_ENGINE_DIR) && $(CC) -O2 $(ENGINE_CPU_FLAGS) $(CPPFLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread \
		-I$(HYBRID_ROOT) -include $(HYBRID_ROOT)/lumi_v4_ext.h -DLUMABRI_P2P -DLUMIBRI_P2P -include pthread.h \
		-DCOLI_SEGMENT_ADAPTER -DCOLI_EDGE_ADAPTER -DQWEN36_NO_MAIN -DCOLI_CUDA -c qwen36.c -o build/segment/qwen36.o
	cd $(HYBRID_ENGINE_DIR) && $(CC) -O2 $(ENGINE_CPU_FLAGS) $(CPPFLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread \
		-I$(HYBRID_ROOT) -include $(HYBRID_ROOT)/lumi_v4_ext.h -DLUMABRI_P2P -DLUMIBRI_P2P -include pthread.h \
		-DCOLI_SEGMENT_ADAPTER -DCOLI_EDGE_ADAPTER -DQWEN38_NO_MAIN -DCOLI_CUDA -c qwen38.c -o build/segment/qwen38.o
	cd $(HYBRID_ENGINE_DIR) && $(CC) -O2 $(ENGINE_CPU_FLAGS) $(CPPFLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread \
		-I$(HYBRID_ROOT) -include $(HYBRID_ROOT)/lumi_v4_ext.h -DLUMABRI_P2P -DLUMIBRI_P2P -include pthread.h \
		-DCOLI_SEGMENT_ADAPTER -DCOLI_EDGE_ADAPTER -DOLMOE_NO_MAIN -DCOLI_CUDA -c olmoe.c -o build/segment/olmoe.o
	$(AR) rcs $@ $(HYBRID_ENGINE_DIR)/build/segment/qwen36.o $(HYBRID_ENGINE_DIR)/build/segment/qwen38.o $(HYBRID_ENGINE_DIR)/build/segment/olmoe.o
	rm -f $(COLIBRI_SEGMENT_CUDA_LIB)
	$(AR) rcs $(COLIBRI_SEGMENT_CUDA_LIB) $(addprefix $(HYBRID_ENGINE_DIR)/,$(CUDA_ENGINE_OBJS))
endif
	$(AR) rcs $@ build/segment_hybrid_bridge.o build/v41_adapter.o build/engine_memory.o build/image.o build/vision.o build/draft_head.o
	python3 tools/check_engine_memory.py $@

# Optional local Edge memory diagnostic; requires an existing checkpoint.
build/bench_edge_memory: tests/c/bench_edge_memory.c src/runtime/lumabri_process_memory.h $(COLIBRI_SEGMENT_LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) \
		tests/c/bench_edge_memory.c $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

# Optional diagnostic; requires explicit, already approved household routes.
build/bench_home_hybrid: tests/c/bench_home_hybrid.c tests/c/bench_hybrid_numeric.h tests/c/bench_block_verify.h tests/c/bench_causal_spec.h lumabri_client.h $(PROTO_DEPS) $(SECURE_DEPS) $(COLIBRI_SEGMENT_LIB)
	$(CC) $(CPPFLAGS) -O2 $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) $(ENGINE_MEMORY_FLAGS) -pthread -I$(HYBRID_ENGINE_DIR) \
		-include lumi_v4_ext.h -DLUMABRI_P2P -DLUMIBRI_P2P -DCOLI_SEGMENT_ADAPTER -DCOLI_EDGE_ADAPTER \
		tests/c/bench_home_hybrid.c $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

segment_node: segment_node.c $(HOME_NET_DEPS) lumabri_planner.h lumabri_memory_budget.h lumabri_families.h lumabri_ready.h \
		$(SEGMENT_COMMON) $(COLIBRI_SEGMENT_LIB) $(MACHINE_DEPS) \
		lumabri_run_gate.c lumabri_run_gate.h
	$(CC) $(CPPFLAGS) $(SEGMENT_CFLAGS) -pthread segment_node.c lumabri_segment.c \
		lumabri_segment_discovery.c $(MACHINE_SRC) lumabri_run_gate.c \
		$(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

segment_chat: segment_chat.c lumabri_metrics.h lumabri_stage_metrics.h lumabri_sampling.c lumabri_sampling.h \
		$(SEGMENT_COMMON) $(COLIBRI_SEGMENT_LIB)
	$(CC) $(CPPFLAGS) $(SEGMENT_CFLAGS) -pthread segment_chat.c lumabri_segment.c \
		lumabri_segment_discovery.c lumabri_sampling.c \
		$(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test_home_expert: tests/c/test_home_expert.c segment_node.c $(SEGMENT_COMMON) $(COLIBRI_SEGMENT_LIB) $(MACHINE_DEPS) lumabri_run_gate.c
	$(CC) $(CPPFLAGS) $(SEGMENT_CFLAGS) -pthread tests/c/test_home_expert.c lumabri_segment.c \
		lumabri_segment_discovery.c $(MACHINE_SRC) lumabri_run_gate.c \
		$(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test_backend_routes: tests/c/test_backend_routes.c segment_chat.c lumabri_metrics.h lumabri_stage_metrics.h \
		lumabri_sampling.c lumabri_sampling.h $(SEGMENT_COMMON) $(COLIBRI_SEGMENT_LIB)
	$(CC) $(CPPFLAGS) $(SEGMENT_CFLAGS) -pthread tests/c/test_backend_routes.c lumabri_segment.c \
		lumabri_segment_discovery.c lumabri_sampling.c \
		$(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test_segment_close: tests/c/test_segment_close.c segment_chat.c lumabri_metrics.h lumabri_stage_metrics.h \
		lumabri_sampling.c lumabri_sampling.h $(SEGMENT_COMMON) $(COLIBRI_SEGMENT_LIB)
	$(CC) $(CPPFLAGS) $(SEGMENT_CFLAGS) -pthread tests/c/test_segment_close.c lumabri_segment.c \
		lumabri_segment_discovery.c lumabri_sampling.c \
		$(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test_sampling: tests/c/test_sampling.c lumabri_sampling.c lumabri_sampling.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/c/test_sampling.c lumabri_sampling.c -o $@ -lm

.PHONY: segment-direct
segment-direct: segment_node segment_chat

# V4.1 range engine and conformance tests, shared with the household adapter.
# Reuses pinned upstream arithmetic through generated range hooks. Fixture
# creation needs the upstream test dependencies (torch/safetensors/numpy/sympy).
build/v41_range_core.c: tools/prepare_v41_range.py $(ENGINE)/deepseek_v41.c
	python3 tools/prepare_v41_range.py --source $(ENGINE)/deepseek_v41.c --output $@

build/v41_st.h: tools/prepare_v41_range.py $(ENGINE)/st.h
	python3 tools/prepare_v41_range.py --artifact st --source $(ENGINE)/st.h --output $@

build/v41_st_gguf.h: tools/prepare_v41_range.py $(ENGINE)/st_gguf.h
	python3 tools/prepare_v41_range.py --artifact st_gguf --source $(ENGINE)/st_gguf.h --output $@

build/v41_gguf.h: tools/prepare_v41_range.py tools/prepare_gguf_adapters.py $(ENGINE)/gguf.h
	python3 tools/prepare_v41_range.py --artifact gguf --source $(ENGINE)/gguf.h --output $@

build/v41_adapter.o build/test_v41_range build/test_v41_transport build/test_v41_abi build/test_v41_mixed_gguf: build/v41_st.h build/v41_st_gguf.h build/v41_gguf.h

build/test_v41_range: tests/c/test_v41_range.c engine_patches/v41_boundary.h engine_patches/v41_lifecycle.h build/v41_range_core.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) -O2 $(OMP_FLAGS) -pthread -I. -Ibuild -I$(ENGINE) tests/c/test_v41_range.c -o $@ -lm $(OMP_LIBS)

build/test_v41_transport: tests/c/test_v41_transport.c engine_patches/v41_boundary.h engine_patches/v41_lifecycle.h build/v41_range_core.c lumabri_segment.c lumabri_segment.h $(PROTO_DEPS) $(SECURE_DEPS) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) -O2 $(OMP_FLAGS) -pthread -I. -Ibuild -I$(ENGINE) tests/c/test_v41_transport.c lumabri_segment.c -o $@ -lm $(OMP_LIBS)

build/test_v41_abi: tests/c/test_v41_abi.c engine_patches/v41_adapter.h engine_patches/v41_boundary.h engine_patches/v41_lifecycle.h $(wildcard planner_adapters/*.h) src/runtime/lumabri_v41_contract.h build/v41_range_core.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) -O2 $(OMP_FLAGS) -pthread -I. -Ibuild -I$(ENGINE) tests/c/test_v41_abi.c $(ENGINE)/segment_runtime.c $(ENGINE)/edge_runtime.c -o $@ -lm $(OMP_LIBS)

build/test_v41_memory: tests/c/test_v41_memory.c lumabri_planner.h lumabri_families.h $(wildcard planner_adapters/*.h)
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -I. tests/c/test_v41_memory.c -o $@ -lm

.PHONY: test-v41-memory-existing
test-v41-memory-existing: build/test_v41_memory
	python3 tests/integration/v41_memory_test.py --fixture build/v41-tiny --probe build/test_v41_memory

build/v41_upstream: build/segment-sources build/segment-options
	mkdir -p build
	$(CC) $(CPPFLAGS) -O2 $(OMP_FLAGS) -pthread $(ENGINE)/deepseek_v41.c -o $@ -lm $(OMP_LIBS)

build/v41-tiny/ref.json: $(ENGINE)/tools/make_dsv41_tiny.py $(ENGINE)/tools/dsv41_ref.py
	python3 $(ENGINE)/tools/make_dsv41_tiny.py --out build/v41-tiny --emit-ref $@ --max-new 16 --prompt-len 8

.PHONY: test-v41-range test-v41-range-existing test-v41-transport-existing test-v41-abi-existing
test-v41-range: build/v41-tiny/ref.json
	$(MAKE) test-v41-range-existing

# Native CI downloads the reference generated on Linux; it must not require
# PyTorch or regenerate a different reference on the target machine.
test-v41-range-existing: build/test_v41_range build/v41_upstream
	test -f build/v41-tiny/ref.json
	python3 tests/integration/v41_build_guard_test.py --source $(ENGINE)/deepseek_v41.c
	SNAP=build/v41-tiny OMP_NUM_THREADS=1 CTX=128 V41_ENGRAM_ROWS=32 build/v41_upstream 8 build/v41-tiny/ref.json
	OMP_NUM_THREADS=1 build/test_v41_range build/v41-tiny
	OMP_NUM_THREADS=2 build/test_v41_range build/v41-tiny

test-v41-transport-existing: build/test_v41_transport
	OMP_NUM_THREADS=1 build/test_v41_transport build/v41-tiny
	OMP_NUM_THREADS=2 build/test_v41_transport build/v41-tiny

test-v41-abi-existing: build/test_v41_abi
	OMP_NUM_THREADS=1 build/test_v41_abi build/v41-tiny
	OMP_NUM_THREADS=2 build/test_v41_abi build/v41-tiny

test-segment-direct-real: tracker maintainer liblumabri.so lumabri \
		segment-direct test_sampling
	./test_sampling
	bash ./tests/integration/segment_direct_test.sh
	bash ./tests/integration/segment_relay_test.sh
	bash ./tests/integration/segment_failover_test.sh
	bash ./tests/integration/segment_native_test.sh

test-segment-relay-real: tracker segment-direct
	bash ./tests/integration/segment_relay_test.sh

test-segment-failover-real: tracker segment-direct
	bash ./tests/integration/segment_failover_test.sh

test-segment-priority-real: tracker segment-direct
	bash ./tests/integration/segment_priority_test.sh

test-relay-exec: tracker expert_node test_relay_exec fixture
	bash ./tests/integration/relay_exec_test.sh

test_swarm_fed: tests/c/test_swarm_fed.c $(PROTO_DEPS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread tests/c/test_swarm_fed.c -o $@ -lm

test-swarm-fed: tracker maintainer liblumabri.so expert_node test_swarm_fed fixture
	bash ./tests/integration/swarm_fed_exec_test.sh

test-assign-race: tracker
	bash ./tests/integration/assign_race_test.sh

test-partial-phase2: tracker phase2 fixture
	bash ./tests/integration/partial_phase2_test.sh

test-elastic: tracker expert_node fixture
	bash ./tests/integration/elastic_hold_test.sh

test-resident: tracker swarm_probe expert_node fixture
	bash ./tests/integration/resident_hold_test.sh

# Segment keeps attention/state local while a complete MoE layer is served by
# a strict-RAM Expert donor. The second run kills that donor and proves that
# the unchanged local Colibri kernel takes over without losing the session.
test-segment-hybrid: tracker swarm_probe expert_node segment_node segment_chat fixture
	ENGINE=$(ENGINE) bash ./tests/integration/segment_hybrid_test.sh

test-local-source: tracker maintainer swarm_probe $(SHIM_LIB)
	python3 tests/integration/local_weight_source_test.py

test-cas: tracker maintainer liblumabri.so test_shim
	bash ./tests/integration/cas_test.sh

test-key-rotation: test_key_rotation
	./test_key_rotation

test-hedge: test_hedge
	./test_hedge

test-segment-v2: test_segment_v2
	./test_segment_v2

# The Segment gates that need real nodes: slower than `make test`, and the
# ones that actually answer step 0 of the roadmap.
test-segment-split: tracker segment_node segment_chat
	bash ./tests/integration/segment_split_test.sh

test-segment-budget: tracker segment_node segment_budget_probe
	$(PYTHON) tests/integration/segment_physical_budget_test.py
	bash ./tests/integration/segment_budget_test.sh

test-multi-session: tracker segment_node segment_chat
	bash ./tests/integration/multi_session_test.sh

test-segment-coverage: tracker segment_node segment_chat
	bash ./tests/integration/segment_coverage_test.sh

test-adapters: tracker segment_node segment_chat
	bash ./tests/integration/adapter_conformance_test.sh

test-segment-discovery: tracker test_segment_discovery
	bash ./tests/integration/segment_discovery_test.sh

test: all test_weight_cache test_key_rotation test_hedge test_local_fallback test_nat_adopt test_verify_failover test_rtt_refresh test_segment_v2 test_accum_order test_hybrid_parallel test_residency_report test_model_family test_planner test_cluster test_memory_budget \
		test_inventory test_home test_chat_ui test_calibration test_catalogue_advice test_metrics \
		test_segment_discovery test_swarm_detail test_relay_rate test_machine \
		test_meminfo test_compute_lease test_content_filter \
		test_scheduler test_run_gate test_tcp_latency test_planner_io
	./test_chat_ui home-settings
	$(PYTHON) tests/integration/test_prerequisites_test.py
	./test_tracker_history
	bash ./tests/integration/selftest.sh
	bash ./tests/integration/donate_test.sh
	bash ./tests/integration/signed_donor_test.sh
	bash ./tests/integration/hot_cache_integrity_test.sh
	bash ./tests/integration/role_test.sh
	bash ./tests/integration/serve_failfast_test.sh
	bash ./tests/integration/exec2_test.sh
	bash ./tests/integration/security_test.sh
	bash ./tests/integration/expert_input_test.sh
	bash ./tests/integration/prefetch_policy_test.sh
	bash ./tests/integration/cas_test.sh
	bash ./tests/integration/relay_exec_test.sh
	bash ./tests/integration/peer_identity_test.sh
	bash ./tests/integration/key_test.sh
	bash ./tests/integration/sign_test.sh
	bash ./tests/integration/crypto_test.sh
	bash ./tests/integration/secure_test.sh
	bash ./tests/integration/encrypted_transport_test.sh
	bash ./tests/integration/verify_failover_test.sh
	./test_key_rotation
	./test_hedge
	./test_local_fallback
	./test_accum_order
	./test_residency_report
	./test_model_family
	bash ./tests/integration/model_family_test.sh
	python3 tests/integration/capability_catalogue_test.py
	bash ./tests/integration/catalog_test.sh
	./test_inventory
	./test_home
	$(MAKE) test-home-monitor
	$(MAKE) test-ready-pipe
	$(MAKE) test-home-network
	python3 ./tests/integration/chat_ui_test.py
	python3 ./tests/integration/home_flow_output_test.py
	python3 ./tests/integration/package_household_test.py
	python3 ./tests/integration/release_archive_test.py
	python3 ./tests/integration/prepare_engine_source_test.py
	python3 ./tests/integration/preload_path_test.py
	python3 tests/ui_text_test.py
	python3 tests/integration/workspace_navigation_test.py
	python3 tests/integration/storage_ui_test.py
	python3 ./tests/integration/lan_inventory_test.py
	python3 tests/integration/household_network_test.py
	python3 tests/integration/household_service_test.py
	bash ./tests/integration/hosted_chat_test.sh
	bash ./tests/integration/tui_test.sh
	./test_planner
	./test_planner_io
	python3 tests/integration/native_shim_readiness_test.py
	python3 tests/integration/native_shim_test.py
	python3 tests/integration/local_weight_source_test.py
	./test_cluster
	./test_memory_budget
	./test_weight_cache
	./test_calibration
	./test_reply_stream
	./test_chat_ui reply-errors
	./test_catalogue_advice
	./test_metrics
	./test_hybrid_parallel
	./test_secure_transport
	./test_socket_transport
	./test_tcp_latency
	./test_nat_adopt
	bash ./tests/integration/rtt_refresh_test.sh
	./test_segment_v2
	./test_meminfo
	./test_process_memory
	./test_engine_memory
	./test_engine_memory_guard
	./test_memlock
	python3 tests/integration/engine_memory_boundary_test.py
	./test_serve_control
	./test_host_session_pool
	./test_host_drain
	./test_node_control
	./test_compute_lease
	./test_compute_broker
	./test_portfolio
	./test_chat_ui service-codec
	./test_content_filter
	./test_scheduler
	./test_run_gate
	python3 ./test_swarm_bench.py
	python3 ./test_production_check.py
	python3 ./test_swarm_soak.py
	bash ./tests/integration/production_gate_test.sh
	bash ./tests/integration/segment_discovery_test.sh
	bash ./tests/integration/swarm_detail_test.sh
	bash ./tests/integration/relay_rate_test.sh
	bash ./tests/integration/machine_governor_test.sh
	bash ./tests/integration/doctor_test.sh

# ---- deploy -------------------------------------------------------------
# make install                    → /usr/local (needs sudo)
# make install PREFIX=$$HOME/.local  → per-user, no root
# Every binary lands in PREFIX/bin (they find each other via /proc/self/exe)
# and the shim in PREFIX/lib/lumabri. Phase-2 binaries are installed when
# they have been built (make phase2 ENGINE=...).
PREFIX ?= /usr/local

# Deliberately small, complete household install. Unlike the historical
# optional loop below, a missing Segment service is a build/install failure.
install-household: household swarm_probe
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/lib/lumabri"
	install -m 755 lumabri lumabri-agent $(FETCH_BINARY) tracker maintainer swarm_probe segment_node segment_chat "$(DESTDIR)$(PREFIX)/bin/"
	install -m 644 $(SHIM_LIB) tools/setup-household-firewall.ps1 "$(DESTDIR)$(PREFIX)/lib/lumabri/"

.PHONY: install-household

install: all
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib/lumabri
	install -m 755 lumabri lumabri-agent $(FETCH_BINARY) tracker maintainer swarm_probe $(DESTDIR)$(PREFIX)/bin/
	install -m 644 $(SHIM_LIB) $(DESTDIR)$(PREFIX)/lib/lumabri/
	install -m 644 tools/setup-household-firewall.ps1 $(DESTDIR)$(PREFIX)/lib/lumabri/
	@for b in expert_node expert_node_glm expert_node_inkling expert_node_kimi \
	         expert_node_deepseek expert_node_qwen36 \
	         olmoe_p2p colibri_p2p inkling_p2p kimi_k3_p2p deepseek_p2p qwen36_p2p \
	         segment_node segment_chat; do \
	    [ -f $$b ] && install -m 755 $$b $(DESTDIR)$(PREFIX)/bin/ || true; done
	@echo "installed under $(DESTDIR)$(PREFIX)"

clean:
	rm -f tracker maintainer liblumabri.so liblumabri.dylib test_shim swarm_probe lumabri lumabri-agent lumabri-fetch lumabri-kube \
	      test_relay_exec test_swarm_fed test_key_rotation test_hedge \
	      test_local_fallback test_accum_order test_hybrid_parallel test_residency_report \
	      test_model_family test_planner test_planner_io test_cluster test_memory_budget test_calibration test_catalogue_advice test_metrics test_inventory test_home test_home_expert test_chat_ui test_weight_cache segment_budget_probe \
	      test_nat_adopt test_rtt_refresh \
	      test_verify_failover test_segment_v2 test_segment_discovery test_sampling \
	      test_swarm_detail test_relay_rate test_machine test_meminfo test_process_memory test_engine_memory test_engine_memory_guard test_memlock test_serve_control test_host_session_pool test_hosted_sessions test_host_drain test_node_control \
	      test_compute_lease test_content_filter test_scheduler test_run_gate \
	      test_compute_broker test_portfolio test_reply_stream test_image_prepare test_api_compat test_api_json test_api_http test_api_access test_chat_store test_model_routes test_replica_admission test_replica_rank test_replay_prefix test_capacity test_portfolio_policy test_elastic_policy test_retired_receipts test_allocation_lifetime test_journal_index test_tracker_history \
	      test_segment_v2_tsan tracker_tsan \
	      segment_node segment_chat test_backend_routes test_segment_close test_tcp_latency test_socket_transport test_secure_transport segment_node_asan segment_chat_asan \
	      segment_node_tsan segment_chat_tsan \
	      olmoe_p2p colibri_p2p inkling_p2p kimi_k3_p2p deepseek_p2p qwen36_p2p \
	      expert_node expert_node_glm expert_node_inkling expert_node_kimi \
	      expert_node_deepseek expert_node_qwen36
	rm -rf build

.PHONY: all check-warnings test test-chat-ui clean install phase2 phase2-glm engines chatters phase2-all \
        fixture test-phase2 \
        test-phase2-glm test-phase2-inkling test-phase2-kimi \
        test-phase2-deepseek test-engines \
        patches patches-check test-relay-exec test-swarm-fed test-assign-race test-partial-phase2 test-elastic \
        test-cas test-key-rotation test-hedge test-segment-v2 \
        test-segment-discovery segment-direct test-segment-direct-real \
        test-segment-relay-real test-segment-failover-real test-segment-hybrid \
        test-machine-governor test-doctor test-sanitize test-thread-sanitize \
        production-gate

# Media parsing changes must rebuild gateway consumers.
lumabri test_chat_ui test_api_compat: src/runtime/lumabri_api_images.h src/runtime/lumabri_media.h src/runtime/lumabri_image.h

build/test_vision_segment: tests/c/test_vision_segment.c $(COLIBRI_SEGMENT_LIB)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

# Portable durable evidence formats shared by both keeper implementations.
lumabri test_chat_ui test_host_session_pool test_host_drain test-home-monitor test_retired_receipts test_allocation_lifetime: src/protocol/lumabri_retired_receipt_wire.h src/protocol/lumabri_allocation_lifetime_wire.h

# Build-time metadata is committed; installed catalogues require no Python.
CAPABILITY_DEPS = src/planner/lumabri_capabilities.h src/planner/lumabri_colibri_capabilities_data.h
lumabri segment_budget_probe segment_node segment_chat test_model_family test_planner test_planner_io test_chat_ui test_cluster test_memory_budget test_calibration: $(CAPABILITY_DEPS)

# Read header metadata through the same positioned I/O used by the planner.
GGUF_METADATA_DEPS = src/planner/lumabri_gguf_json.h src/planner/lumabri_gguf_metadata.h src/planner/lumabri_gguf_tokenizers_data.h src/planner/lumabri_gguf_import.h
lumabri test_chat_ui: $(GGUF_METADATA_DEPS)
build/test_gguf_inventory: tests/c/test_gguf_inventory.c lumabri_planner.h $(wildcard planner_adapters/*.h) $(CAPABILITY_DEPS) $(GGUF_METADATA_DEPS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ -lm
.PHONY: test-gguf-inventory
test-gguf-inventory: build/test_gguf_inventory
	$(PYTHON) tests/integration/gguf_inventory_test.py

.PHONY: test-gguf-metadata test-gguf-catalogue test-gguf-runtime
test-gguf-metadata: build/test_gguf_inventory
	$(PYTHON) tools/sync_gguf_types.py --engine $(ENGINE) --check
	$(PYTHON) tools/sync_gguf_tokenizers.py --engine $(ENGINE) --check
	$(PYTHON) tests/integration/gguf_inventory_test.py
	$(PYTHON) tests/integration/gguf_memory_test.py
	$(PYTHON) tests/integration/gguf_metadata_test.py $(ENGINE)

test-gguf-catalogue: lumabri
	$(PYTHON) tests/integration/gguf_catalogue_test.py

build/gguf-upstream-oracle: tests/c/olmoe_upstream_oracle.c build/segment-sources build/segment-options
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

# GNU ld wrapping verifies even accidental new read paths. Other platforms
# exercise the same source-offline household test through their native shim.
GGUF_READ_GUARD =
ifeq ($(shell uname -s),Linux)
GGUF_READ_GUARD = -DLMB_ORACLE_GUARD_READS -Wl,--wrap=pread,--wrap=read,--wrap=fread
endif
build/gguf-segment-oracle: tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

# One range of a real checkpoint on the CPU or on a card, with fixed rows; see
# docs/HOUSEHOLD_BACKENDS.md. Not part of a test target: it needs a checkpoint.
build/segment-range-probe: tests/c/segment_range_probe.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test-gguf-runtime: build/gguf-upstream-oracle build/gguf-segment-oracle
	$(PYTHON) tests/integration/gguf_runtime_test.py --upstream build/gguf-upstream-oracle --segment build/gguf-segment-oracle

build/qwen-upstream-oracle: tests/c/qwen_upstream_oracle.c build/segment-sources build/segment-options
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

lumabri test_chat_ui segment_chat: src/runtime/lumabri_chat_checkpoint.h src/runtime/lumabri_chat_format.h src/runtime/lumabri_muse_chat.h src/runtime/lumabri_mistral_chat.h
.PHONY: test-qwen-architectures
build/qwen-state-oracle: tests/c/qwen_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/test_muse_chat: tests/c/test_muse_chat.c src/runtime/lumabri_chat_format.h src/runtime/lumabri_muse_chat.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $< -o $@ -lm

test-qwen-architectures: build/qwen-upstream-oracle build/qwen-state-oracle build/gguf-segment-oracle segment_budget_probe test_api_compat build/test_muse_chat
	$(PYTHON) tests/integration/qwen_architectures_test.py --engine $(ENGINE) $(QWEN_TEST_OPTIONS)
	$(PYTHON) tests/integration/qwen_chat_template_test.py $(ENGINE)
	./build/test_muse_chat

.PHONY: test-qwen-gguf
build/qwen-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test-qwen-gguf: build/test_gguf_inventory build/qwen-upstream-oracle build/gguf-segment-oracle build/qwen-state-oracle build/qwen-mixed-oracle
	$(PYTHON) tests/integration/qwen_native_gguf_test.py --engine $(ENGINE) $(QWEN_GGUF_TEST_OPTIONS)

build/glm-upstream-oracle: tests/c/glm_upstream_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

build/test_mistral_chat: tests/c/test_mistral_chat.c src/runtime/lumabri_chat_format.h src/runtime/lumabri_mistral_chat.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $< -o $@ -lm

.PHONY: test-mistral-segments
build/mistral-state-oracle: tests/c/mistral_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/mistral-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) -DLMB_MIXED_FAMILY='"glm"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test-mistral-segments: build/test_gguf_inventory build/glm-upstream-oracle build/gguf-segment-oracle build/mistral-state-oracle build/mistral-mixed-oracle test_api_compat build/test_mistral_chat
	$(PYTHON) tests/integration/mistral_segment_test.py --engine $(ENGINE) $(MISTRAL_TEST_OPTIONS)
	$(PYTHON) tests/integration/qwen_chat_template_test.py $(ENGINE)
	./build/test_mistral_chat

.PHONY: test-glm-gguf
test-glm-gguf: build/test_gguf_inventory build/glm-upstream-oracle build/gguf-segment-oracle build/mistral-state-oracle build/mistral-mixed-oracle
	$(PYTHON) tests/integration/glm_native_gguf_test.py --engine $(ENGINE) $(GLM_GGUF_TEST_OPTIONS)

build/glm53-upstream-oracle: tests/c/glm53_upstream_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

.PHONY: test-glm53-gguf
build/glm53-state-oracle: tests/c/mistral_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) -DLMB_STATE_FAMILY='"glm53"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/glm53-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) -DLMB_MIXED_FAMILY='"glm53"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test-glm53-gguf: build/test_gguf_inventory build/glm53-upstream-oracle build/gguf-segment-oracle build/glm53-state-oracle build/glm53-mixed-oracle
	$(PYTHON) tests/integration/glm53_native_gguf_test.py --engine $(ENGINE) $(GLM53_GGUF_TEST_OPTIONS)

build/kimi-upstream-oracle: tests/c/kimi_upstream_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

build/kimi-state-oracle: tests/c/mistral_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) -DLMB_STATE_FAMILY='"kimi"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/kimi-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) -DLMB_MIXED_FAMILY='"kimi"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

.PHONY: test-kimi-gguf
test-kimi-gguf: build/test_gguf_inventory build/kimi-upstream-oracle build/gguf-segment-oracle build/kimi-state-oracle build/kimi-mixed-oracle
	$(PYTHON) tests/integration/kimi_native_gguf_test.py --engine $(ENGINE) $(KIMI_GGUF_TEST_OPTIONS)

build/inkling-upstream-oracle: tests/c/inkling_upstream_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

build/inkling-state-oracle: tests/c/mistral_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) -DLMB_STATE_FAMILY='"inkling"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/inkling-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) -DLMB_MIXED_FAMILY='"inkling"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

.PHONY: test-inkling-gguf
test-inkling-gguf: build/test_gguf_inventory build/inkling-upstream-oracle build/gguf-segment-oracle build/inkling-state-oracle build/inkling-mixed-oracle
	$(PYTHON) tests/integration/inkling_native_gguf_test.py --engine $(ENGINE) $(INKLING_GGUF_TEST_OPTIONS)
build/qwen38-upstream-oracle: tests/c/qwen38_upstream_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

# The MTP head's proposals in the unmodified engine, whole model in one process.
build/qwen38-mtp-oracle: tests/c/qwen38_mtp_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(ENGINE_CPU_FLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

build/qwen38-state-oracle: tests/c/mistral_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) -DLMB_STATE_FAMILY='"qwen38"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/qwen38-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) -DLMB_MIXED_FAMILY='"qwen38"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

# Drafts across the segments: real tracker, two segments per family and the
# chatter on loopback. Replies with drafts must equal replies without them and
# cost fewer than one network round per token (docs/DRAFTS.md).
.PHONY: test-drafts
build/draft-room-oracle: tests/c/draft_room_oracle.c engine_patches/segment_draft.h $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/draft-head-oracle: tests/c/draft_head_oracle.c src/runtime/lumabri_draft_head.h engine_patches/qwen38_draft_head.h $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

test-drafts: build/test_gguf_inventory build/draft-room-oracle build/draft-head-oracle build/qwen38-mtp-oracle tracker segment_node segment_chat test_segment_v2
	./test_segment_v2
	$(PYTHON) tests/integration/drafts_test.py --engine $(ENGINE)

ifneq ($(HAVE_COLIBRI_SEGMENT),)
test: test-drafts
endif

.PHONY: test-qwen38-gguf
test-qwen38-gguf: build/test_gguf_inventory build/qwen38-upstream-oracle build/gguf-segment-oracle build/qwen38-state-oracle build/qwen38-mixed-oracle
	$(PYTHON) tests/integration/qwen38_native_gguf_test.py --engine $(ENGINE) $(QWEN38_GGUF_TEST_OPTIONS)

build/v4-upstream-oracle: tests/c/v4_upstream_oracle.c $(DS_OBJS) $(DS_SIBLING_OBJS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DS_UNIT_CFLAGS) $< $(DS_OBJS) $(DS_SIBLING_OBJS) -o $@ -lm

build/v4-state-oracle: tests/c/mistral_state_oracle.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wno-unused-function $(OMP_FLAGS) -pthread -I$(ENGINE) -DLMB_STATE_FAMILY='"deepseek_v4"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

build/v4-mixed-oracle: tests/c/qwen_mixed_oracle.c tests/c/edge_segment_greedy.c $(COLIBRI_SEGMENT_LIB) build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OMP_FLAGS) -pthread -I$(ENGINE) $(GGUF_READ_GUARD) -DLMB_MIXED_FAMILY='"deepseek_v4"' $< $(COLIBRI_SEGMENT_LIB) -o $@ -lm $(OMP_LIBS)

.PHONY: test-v4-gguf
test-v4-gguf: build/test_gguf_inventory build/v4-upstream-oracle build/gguf-segment-oracle build/v4-state-oracle build/v4-mixed-oracle
	$(PYTHON) tests/integration/v4_native_gguf_test.py --engine $(ENGINE) $(V4_GGUF_TEST_OPTIONS)


build/v41-gguf-upstream-oracle: tests/c/v41_gguf_upstream_oracle.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) -O2 $(OMP_FLAGS) -pthread -I$(ENGINE) $< -o $@ -lm $(OMP_LIBS)

.PHONY: test-v41-gguf
build/test_v41_mixed_gguf: tests/c/test_v41_mixed_gguf.c tests/c/test_v41_abi.c engine_patches/v41_adapter.h engine_patches/v41_boundary.h engine_patches/v41_lifecycle.h $(wildcard planner_adapters/*.h) src/runtime/lumabri_v41_contract.h build/v41_range_core.c build/segment-sources build/segment-options
	$(CC) $(CPPFLAGS) -O2 $(OMP_FLAGS) -pthread -I. -Ibuild -I$(ENGINE) tests/c/test_v41_mixed_gguf.c $(ENGINE)/segment_runtime.c $(ENGINE)/edge_runtime.c -o $@ -lm $(OMP_LIBS)

test-v41-gguf: build/test_gguf_inventory build/v41-gguf-upstream-oracle build/test_v41_abi build/test_v41_mixed_gguf
	$(PYTHON) tests/integration/v41_native_gguf_test.py --engine $(ENGINE) $(V41_GGUF_TEST_OPTIONS)
