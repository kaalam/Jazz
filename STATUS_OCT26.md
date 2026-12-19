# Jazz status — October 2026

Assessment date: 27 October 2026. Reviewed checkout: `3d2dd613`, Jazz 1.26.1.

## Executive summary

1. **The server and tensor-storage foundation is substantial, but its production maturity needs qualification.** `jazz_elements`, `jazz_main`, and the storage-facing part of `BaseAPI` implement useful functionality with extensive tests. This review nevertheless found serious defects: a reproduced URL-parser buffer overflow, unsafe default LMDB concurrency, insufficient validation of received binary blocks, corrupted multi-chunk HTTP downloads, and gaps in request cleanup and server configuration. Keep this foundation and harden it before adding workloads that depend on its correctness. See [Chapter 1](#1-mature-functionality-and-serious-issues).

2. **The ONNX execution engine is largely missing.** There are dtype mappings, operator metadata, a Snippet representation, API routing, and a runtime dependency. There is no implemented model-session-inference path: Core's operations return `SERVICE_NOT_IMPLEMENTED`. Loading, tensor binding, execution, ownership, resource limits, and failure handling all remain. The shortest useful route is importing approved ONNX artifacts and running a bounded CPU subset; finishing Bebop or an ONNX assembler is unnecessary for that. See [Chapter 2](#2-what-is-missing-for-safe-onnx-execution).

3. **Storage-connected inference needs an explicit execution contract.** Jazz must bind named model inputs to versioned storage objects, validate their types and shapes, obtain consistent input data, run outside database transactions, and publish outputs with defined atomicity and provenance. The existing container/function/assignment interfaces provide a useful starting point, but do not supply these guarantees. This can be built in Core plus a small model registry without waiting for the current `jazz_models` design. See [Chapter 3](#3-serving-models-connected-to-stored-tensors).

4. **A small pipeline layer makes sense; a general RL platform should wait.** A modular C++ monolith could offer compact deployment, fewer data transfers, reusable intermediate tensors, and integrated run history. Its strongest case is bounded, data-heavy, single-node inference and rollout workloads. Remote-LLM agents and distributed training gain less. Start with inference, then declarative pipelines and policy rollout; use external trainers initially. Compare against Python plus ONNX Runtime and against Triton, including its in-process API, before committing to a larger runtime. See [Chapter 4](#4-pipelines-agents-rl-and-the-case-for-a-monolith).

## Review basis

This assessment distinguishes implemented behavior from declarations, comments, and tests that intentionally assert an unimplemented result. Findings below say when they were reproduced; other defect findings follow directly from source inspection. Architecture and effort estimates are engineering judgments.

The test executable built successfully in a separate copy under `/tmp`, with GCC 13.3 and the installed dependencies. Its full suite reported **86 cases: 72 passed, 14 failed; 30,275 assertions: 30,261 passed, 14 failed**. Thirteen failing cases stopped at network-interface discovery, which is restricted in this environment; one assumes a running systemd process. These results establish useful coverage, but do not establish a clean integration-test pass. Focused checks independently reproduced the URL overflow and download corruption. Details are in the [validation appendix](#appendix-validation-performed).

## 1. Mature functionality and serious issues

### 1.1 What is implemented and worth preserving

| Area | Implemented foundation | Qualification |
| --- | --- | --- |
| Blocks, tensors, tuples, kinds | Typed contiguous data, shape metadata, strings, attributes, filtering, text conversion, tuple members and schema-like kinds | Native binary representation needs a stronger validation boundary. |
| Container ownership | Transactions, allocation accounting, owner-directed destruction and block lifetimes | Request cancellation must release this ownership correctly. |
| Volatile storage | Index, deque, queue and tree containers, with substantial behavioral and stress tests | These primitives are not a durable job scheduler. |
| Persistent storage | LMDB databases, block reads/writes/deletes, metadata and tuple-member retrieval | Locking, error handling and durability defaults need attention. |
| Channels | Files, outbound HTTP, ZeroMQ and shell execution | These are powerful administrative capabilities; deployment policy matters. |
| HTTP and static apps | libmicrohttpd request dispatch, GET/HEAD/PUT/DELETE/OPTIONS, startup import of static assets and MIME attributes | Static app serving exists; public-service hardening is incomplete. |
| Storage API | Locator parsing, local/remote access, attributes, conversion, function arguments and assignment | Much of this mature behavior physically resides in `jazz_core/base_api.*`. |

This supports the intended maturity split at a functional level. The important refinement is that **maturity follows execution paths, not directory names**: the mature HTTP storage API depends on `BaseAPI` inside `jazz_core`, while Core's ONNX runner remains unimplemented.

Storing vectors here means storing tensor data. It does not yet mean providing a vector database with nearest-neighbor indexing. The embedding/indexing ambitions in `jazz_models/data_space.h` are mostly commented-out interfaces; the active `DataSpace` currently adds a `grid` map (`server/src/jazz_models/data_space.h:354–365`).

### 1.2 Serious findings

#### M1 — Critical: forwarded URL parsing can overwrite the stack

`BaseAPI::parse()` copies a node-qualified URL suffix into `q_state.url` with unbounded `strcpy`, before subsequent parsing can reject the input (`server/src/jazz_core/base_api.cpp:512–516`). The HTTP callback reaches this parser (`server/src/jazz_main/instances.cpp:255–265`).

A focused AddressSanitizer check reproduced a stack-buffer overflow with a node-qualified path followed by a 3,000-character suffix. ASan reported a 3,001-byte write beyond the `ApiQueryState` stack object. This is a memory-safety defect in the existing HTTP/API path, independent of ONNX.

**Required action:** bound the complete incoming request representation before copying; retain bounds checks at each parser transition. Add regression and parser fuzz tests under sanitizers. A later syntax error does not undo an earlier overwrite.

#### M2 — Critical: default LMDB locking contradicts concurrent HTTP access

The checked-in configuration enables `MDB_NOLOCK=1` (`server/config/jazz_config.ini:242`). Persisted applies it when opening the environment (`server/src/jazz_elements/persisted.cpp:95–135`). However, ordinary writes and reads do not acquire a common replacement lock (`persisted.cpp:448–524`, `664–721`), while HTTP uses a thread per connection (`server/src/jazz_main/server.cpp:106–108`).

The bundled LMDB contract explicitly requires callers using `MDB_NOLOCK` to enforce single-writer semantics and protect readers from overlapping writers (`server/src/lmdb/lmdb.h:619–625`). Container allocation locks do not protect the database transaction lifetime. Concurrent requests therefore violate the storage engine's concurrency contract, risking corruption and invalid reads.

There is a separate database-handle problem: `source_dbi` lookups occur outside the lock used by database creation/removal. Concurrent entity administration can race with ordinary operations and invalidate a handle or map iterator (`persisted.cpp:474–496`, `676–698`, `832–909`, `922–950`).

**Required action:** enable normal LMDB locking, then make database-handle lookup and lifetime safe during entity changes. Size reader capacity for actual concurrency; the configured reader limit is 16 while the nominal HTTP pool setting is 32. Test concurrent reads, writes and entity lifecycle operations against a real environment.

#### M3 — High: a matching payload hash is treated as binary-block validation

Received data can be promoted to a native block after a total-length comparison and `check_hash()` (`server/src/jazz_elements/container.h:447–481`, `515–534`). The hash covers the payload, excluding the header (`server/src/jazz_elements/block.h:435–448`). There is no corresponding complete validation of type, rank, cell count, strides, attribute boundaries, string offsets, or nested tuple offsets.

Consequently, metadata can disagree with the allocation while the payload hash remains valid. Downstream code trusts that metadata when copying, finding strings/attributes, and serializing tensors. This is a source-confirmed unsafe input boundary; a complete exploit or exhaustive malformed-block campaign was outside this review.

**Required action:** introduce one size-aware structural validator before received bytes become a native block. Check arithmetic, all ranges and nested structures, and reject in-memory-only representations. Checksums can detect accidental corruption, but cannot establish structural safety or authenticity. Apply the same rules to uploaded models' containing blocks.

#### M4 — High for exposed deployments: the stock API exposes administrative capabilities

The default configuration enables shell execution, full filesystem access, outbound HTTP and ZeroMQ (`server/config/jazz_config.ini:129–132`). The generic HTTP callback dispatches API operations without an authentication/authorization step. Shell execution ultimately reaches `popen()` (`server/src/jazz_elements/channel.cpp:954–992`). The generated instance wiring selects the stock `API` (`server/src/uplifted/uplifted_instances.cpp:3–5`).

These capabilities can be intentional for a trusted administrative service. They are a serious boundary problem if the same reachable service hosts an ordinary browser app or accepts untrusted clients. The optional InternalAPI sketch inspected here only changes identification; it does not implement access policy.

**Required action:** provide a restricted serving configuration, disable unused channels, and define authorization for storage and execution. A proxy can provide authentication and TLS, but still needs route/capability policy. Protect every callable form, including assignment and function syntax. Existing GET requests can mutate state, so an assumption that all GET access is harmless would be incorrect (`server/src/jazz_core/base_api.cpp:692–797`).

#### M5 — High: multi-chunk outbound HTTP downloads corrupt data

The curl write callback expands its buffer using the previous length, but copies each new chunk to the beginning rather than to the append position (`server/src/jazz_elements/channel.cpp:61–74`).

A focused test using the actual callback with chunks `abc` and `def` produced six bytes containing `def` followed by three zero bytes, instead of `abcdef`. This affects outbound HTTP retrieval and node forwarding. Depending on the returned format, the result is silent content corruption or a later block/hash failure. It would also break model downloads.

**Required action:** correct chunk assembly and verify large, deliberately fragmented transfers for binary blocks and ordinary files. Small single-chunk test responses cannot establish correctness here.

#### M6 — High: interrupted uploads can retain transactions and memory

PUT upload state owns a transaction through `con_cls` (`server/src/jazz_main/instances.cpp:156–174`, `371–377`). Normal completion frees it, but the server does not register a request-completion callback; the source explicitly documents this omission (`instances.cpp:124–125`, `server.cpp:170`). If the peer disconnects mid-upload, that ownership has no completion cleanup path.

Repeated incomplete uploads can consume the one-shot allocation/transaction budget and make the service unavailable. The upload assembly also reallocates and copies the entire accumulated body for every chunk (`server/src/jazz_main/api.cpp:303–322`), producing quadratic copying for many similarly sized chunks. Limits in the HTTP library do not by themselves bound these separately allocated bodies.

**Required action:** use a per-request owner with unconditional completion cleanup; enforce checked body-size limits and deadlines; accumulate with bounded growth or a staged upload mechanism. Verify disconnect, timeout, allocation failure and successful completion.

#### M7 — High: server options and startup status are unreliable

When building `server_options`, each `p_opt++` executes regardless of its preceding `if` (`server/src/jazz_main/server.cpp:129–140`). A zero-valued setting therefore leaves a hole. For the globally instantiated server, zero initialization makes that hole `MHD_OPTION_END`, terminating option processing early. With the checked-in settings, the zero connection limit precedes the configured thread-pool option. Later limits or timeout settings can consequently be silently ignored.

The code also fixes the threading mode to a thread per connection while exposing a pool-size setting. These modes need to be reconciled when fixing option construction; the current setting is not evidence of a bounded worker pool.

Separately, the parent returns startup success immediately after `fork()`, before the child binds the HTTP listener. If `MHD_start_daemon()` fails, the child logs the failure and continues (`server.cpp:154–176`, `192`). A service can therefore appear started while serving nothing.

**Required action:** build a compact option array, validate supported threading combinations, and report readiness only after successful initialization. Test zero/nonzero option combinations and bind failure. Move shutdown work out of the POSIX signal handler as well: it currently calls logging, daemon stop and service teardown directly (`server/src/jazz_main/instances.cpp:438–465`).

#### M8 — High: persistence error handling and default durability need correction

After a failed `mdb_txn_commit()`, `Persisted::put()` branches to `mdb_txn_abort()` on the same handle (`server/src/jazz_elements/persisted.cpp:512–522`). LMDB documents that commit consumes the transaction handle, including when it returns an error (`server/src/lmdb/lmdb.h:1036–1050`). Similar cleanup patterns exist in database administration. A disk-full or I/O failure can therefore lead to invalid handle reuse while trying to recover.

Independently, defaults enable `MDB_NOSYNC` and `MDB_NOMETASYNC` (`server/config/jazz_config.ini:222–238`). A successful write response does not then guarantee survival of a system/power failure. Graceful shutdown calls `mdb_env_sync()`, but that does not establish durability for earlier acknowledgements after a crash. LMDB's precise integrity caveats depend on filesystem write ordering and mapping options (`lmdb.h:582–608`).

**Required action:** encode transaction ownership so commit and abort are mutually exclusive. Test real commit failures, not just wrappers that simulate return codes. Choose and document the acknowledgement/durability contract; use durable defaults where Jazz is the authoritative store.

#### M9 — High when static routes change during traffic: shared route-map access races

Static requests read `www`, an `std::map`, while an API attribute update can insert into it without synchronization (`server/src/jazz_main/api.cpp:165–174`, `465–469`). Concurrent read and modification of this map is undefined behavior. This is a source-confirmed race in dynamically published app routes.

**Required action:** synchronize route access or publish immutable route snapshots. Define deletion/replacement behavior and test serving while routes change.

### 1.3 Maturity conclusion

The existing storage/app-server product is worth preserving. Its current code should be described as a **functionally developed foundation with outstanding safety and reliability fixes**, rather than an unrestricted production-ready base.

The release gate should include the defects above, real HTTP lifecycle tests, storage concurrency and crash tests, and sanitizer runs. Current API tests concentrate on parsing, wiring and structure; the real HTTP callback is excluded from `CATCH_TEST` builds (`server/src/jazz_main/instances.cpp:109`). Passing parser tests does not exercise disconnect cleanup or daemon startup.

For Flutter web deployment, also test the actual generated bundle. Static loading has extension-based MIME mapping, but `.wasm` is absent from that mapping (`server/src/jazz_main/api.cpp:622–657`), and route lookup uses exact stored URLs. A WebAssembly build or client-side deep links may require MIME configuration and an app fallback route. These are concrete deployment requirements, separate from the safety defects.

## 2. What is missing for safe ONNX execution

### 2.1 Existing work versus an executable runtime

| Capability | Actual status |
| --- | --- |
| Jazz/ONNX/ORT dtype names | Implemented lookup table in `server/src/jazz_core/opcodes.cpp:45–64`. |
| Operator catalog | Implemented loading/lookup; generated catalog advertises opset 19. |
| Snippet data format | Tuple fields, state labels, text access and object-byte access exist (`snippet.h:68–111`, `snippet.cpp:54–140`). |
| Runtime/API names | `onnx` and `runtime` are registered (`core.cpp:111–115`). |
| Core startup | Starts BaseAPI, then a TODO; does not initialize an ONNX runtime (`core.cpp:82–102`). |
| Model import/session lifecycle | Unimplemented. Core put/get/remove/header operations return `SERVICE_NOT_IMPLEMENTED`. |
| Tensor binding/inference | Unimplemented. `exec()` and `modify()` return `SERVICE_NOT_IMPLEMENTED` (`core.cpp:250–262`). |
| Session/resource management | Configuration and TODOs only (`core.h:91–93`). |
| Inference correctness tests | Absent; Core tests explicitly require unimplemented responses (`tests/test_core.ctest:77–99`). |

There are no actual environment/session/tensor-creation/Run calls in the project execution code inspected. Linking `libonnxruntime` and using its enums does not establish a working runner. Most of the runtime behavior remains to be written; a percentage based on source lines would be misleading.

### 2.2 The shortest sensible first implementation

Define the first supported product narrowly: **approved, immutable, self-contained ONNX artifacts; CPU inference; dense numeric tensors; named inputs and outputs; bounded synchronous requests**. Explicitly reject unsupported shapes, types and artifact packaging. Add dynamic shapes only to the extent that runtime and service limits can validate them.

Implement environment creation, session options, loading model bytes, signature inspection, tensor creation, named execution, output conversion and error translation. Use RAII or equivalent ownership wrappers for every runtime handle and returned status. Loading a broken model must return a controlled error without damaging existing sessions.

This path can bypass source compilation, graph reconstruction and the opcode catalog. An exported ONNX model already contains its computation graph. Bebop can eventually become an optional authoring layer above the runner.

### 2.3 Tensor adaptation is a correctness boundary

The existing dtype table is useful, but conversion needs a real checked adapter:

| Representation issue | Required decision |
| --- | --- |
| Shape/rank | Jazz caps rank at six and stores sizes/counts in signed `int`; ORT shapes use 64-bit dimensions. Check every multiplication and supported limit before allocation. |
| Scalars and empty axes | Jazz's dimension encoding does not directly express every ONNX shape. All-zero dimensions produce an empty rank-one tensor (`block.h:105–133`). Define scalar and zero-sized-axis behavior explicitly. |
| Booleans | One-byte Jazz booleans can map to ONNX bool; four-byte Jazz booleans need conversion or rejection. Validate NA values. |
| Strings | Jazz cells contain offsets into a string buffer, not ONNX string values. Implement string conversion separately. |
| Missing values | Integer sentinels, categorical values, time values and floating NaNs need explicit semantics. A valid numeric dtype does not imply a valid model feature. |
| Other ONNX values | Sequences, maps, optionals, sparse tensors and unsupported element types need implementations or explicit rejection. |
| Output ownership | Copy or transfer into properly owned Jazz blocks; never retain pointers to released runtime values. |

Evidence: `server/src/jazz_elements/types.h:80–139`, `246–292`; `server/src/jazz_elements/block.h:105–133`; `server/src/jazz_core/opcodes.cpp:45–64`.

Input names, required inputs, dtype, rank, fixed dimensions and shared symbolic dimensions must agree with the loaded model's signature. Define layout and preprocessing as part of the model endpoint contract; raw tensor storage does not explain whether an image is NCHW, normalized, or in the expected color order.

### 2.4 Runtime limits, artifacts and build integration

**Session ownership and scheduling.** Add bounded admission, concurrent-run limits, queue deadlines, cancellation and shutdown draining. Cache sessions by immutable model version and execution configuration. A run must pin its session against eviction/replacement. Budget model and working memory as well as session count: `ONNXRT_MAX_NUM_SESSIONS=16` alone cannot bound memory.

Coordinate HTTP workers with ORT's thread pools. ORT exposes intra/inter-operator threading controls and global pools; uncontrolled per-session pools can multiply resource use. This needs workload-specific tuning and overload tests. [ONNX Runtime thread management](https://onnxruntime.ai/docs/performance/tune-performance/threading.html)

**Artifact admission.** Establish model identity, size limits, supported runtime/provider versions and an approval policy. Initially reject external-weight references or package them explicitly under controlled resolution. Do not permit an uploaded artifact to select arbitrary host files or native extensions. Runtime validation does not bound malicious computation: ORT itself cautions that models may consume excessive memory or compute. For untrusted model execution with hard isolation requirements, use a worker process with enforceable resource limits; catching a runtime error is insufficient. [ONNX Runtime model validation](https://onnxruntime.ai/docs/)

**Versioning.** Track ONNX IR version, per-domain opsets, runtime version and execution-provider dependencies separately. The configured IR value 10 and catalog opset 19 are different axes (`server/config/jazz_config.ini:68`, `server/config/onnx.ini:6`). Pin and test a supported combination rather than inferring compatibility from either number. [ORT compatibility reference](https://onnxruntime.ai/docs/reference/compatibility)

**Build integration.** `config.sh:364` emits `onnx_libpath`, but link commands use undefined `onnx_inclpath` (`_config_/makefile_tail:33–45`, `server/Makefile:165–177`). Default linker directories mask this locally. Correct the generator/template as well as generated output. Also, the server does not compile `onnx.pb.cc` or link protobuf. Current enum-only usage builds; graph parsing/assembly would require those dependencies. Opaque artifact loading through ORT can avoid that extra runtime dependency initially.

**Catalog limitations.** `OnnxParameter` and `OnnxAttribute` retain names and types, but lack a full schema's optional/variadic arguments, coupled type constraints, required/default attributes and operator domains (`server/src/jazz_core/opcodes.h:83–148`). The generator strips optional/sequence wrappers (`server/src/onnx_proto/opcode_ref_builder.py:60–78`). Treat this as authoring metadata, not a complete ONNX validator.

### 2.5 Work remaining and acceptance gates

| Gate | Deliverable | Evidence needed to pass |
| --- | --- | --- |
| 0. Reliable substrate | Chapter 1 fixes on the paths used by inference | HTTP lifecycle, binary validation, storage concurrency and failure tests. |
| 1. CPU vertical slice | Load an approved model, supply owned tensors, run, return owned outputs | Known-output model and numerical comparison with an independent reference. |
| 2. Safe runtime boundary | Checked adapters, controlled errors, pinned sessions, resource budgets | Multiple inputs/outputs, supported dynamic shapes, invalid inputs, failed loads, cancellation, overload and repeated-run leak checks. |
| 3. Storage-backed service | Versioned bindings and controlled output publication from Chapter 3 | Input consistency, concurrent model replacement, output conflicts, retries and restart behavior. |

For planning only, one experienced maintainer familiar with Jazz might obtain a narrow happy-path slice in **roughly 2–4 engineer-weeks**. A bounded, tested storage-backed service, including the substrate work identified here, is more plausibly **a few engineer-months**. These are order-of-magnitude judgments, not measured estimates; storage defects or wider model compatibility can expand the work substantially. GPU serving, a compiler, arbitrary model uploads and distributed execution are additional scope.

## 3. Serving models connected to stored tensors

### 3.1 The useful product boundary

An endpoint should mean: **run this immutable model version on these identified tensor versions, under these execution limits, and return or publish these named results**.

Several primitives already fit. BaseAPI retrieves a stored argument block and calls a container's `exec()` (`server/src/jazz_core/base_api.h:504–535`); assignment can then store a returned block (`base_api.cpp:692–712`). Core can implement this contract without first implementing DataSpace, SemSpace, a compiler, or the current ModelsAPI ambitions.

The missing pieces are model registry/lifecycle, binding, consistency and publication semantics. The registered `brane`/`resolve` routes are placeholders: `ModelsAPI::get()` returns unimplemented, and `Model::start()` does too (`server/src/jazz_models/models_api.cpp:120–149`, `model.cpp:62–66`). A small serving registry should be free to replace those sketches.

### 3.2 A proposed model and run contract

Store an immutable artifact plus a versioned manifest describing its digest, input/output signature, layout/preprocessing, supported provider, limits and optional default bindings. A mutable endpoint alias can point to an approved version. Resolve that alias once per run and retain the resolved identity for its entire lifetime.

For example, the following is a **proposed request structure**, not an existing Jazz API:

```json
{
  "model": {
    "locator": "//lmdb/model_artifacts/classifier_v1",
    "digest": "sha256:<artifact digest>"
  },
  "inputs": {
    "X": {
      "locator": "//lmdb/features/batch_42",
      "version": "<immutable input version>"
    }
  },
  "outputs": {
    "Y": "//lmdb/predictions/run_123_y"
  },
  "write_policy": "create_only",
  "deadline_ms": 1000,
  "idempotency_key": "run_123"
}
```

Version identifiers and durable run IDs must be added deliberately. The existing payload hash excludes metadata and is not a complete identity for a tensor's type, shape and contents. Use an identity/digest scheme covering the semantic object and do not treat the current process-relative creation timestamp as durable versioning.

### 3.3 Safe data flow and transaction boundaries

```mermaid
flowchart LR
    A[Authorize and resolve model version] --> B[Validate bindings and snapshot inputs]
    B --> C[Release database read transactions]
    C --> D[Bounded inference execution]
    D --> E[Validate and own outputs]
    E --> F[Publish outputs and run record]
```

Start by copying inputs into owned blocks. `Persisted::get()` already makes a copy before completing its LMDB transaction (`server/src/jazz_elements/persisted.cpp:263–265`). The lower-level `lock_pointer_to_block()` returns mapped bytes whose validity depends on its transaction; `done_pointer_to_block()` invalidates that pointer (`persisted.cpp:664–737`). Never close the transaction and then hand its pointer to an asynchronous model run.

Keeping a read transaction open across inference is possible only with carefully defined ownership and reader limits, and it retains old database pages while writes continue. It is a later optimization. First establish correct copies and measure their cost. Host-local storage also does not imply GPU-local memory; ORT I/O Binding addresses device placement and transfers separately. [ORT I/O Binding](https://onnxruntime.ai/docs/performance/tune-performance/iobinding.html)

Define these semantics before exposing the endpoint:

1. **Input consistency.** Independent `get()` calls can observe different revisions. Either read all required LMDB inputs in one snapshot, or bind immutable versions explicitly. Across nodes/stores, use versioned objects/manifests; the current forwarding layer supplies no distributed snapshot guarantee.
2. **Output atomicity.** Publishing multiple tensors through independent puts can leave partial results. Initially return/store one tuple containing all outputs, or add a batch transaction that publishes outputs and the successful run record together. For larger artifacts, stage immutable objects and atomically publish a completion manifest.
3. **Conflicts and retries.** Specify create-only/replace/expected-version behavior and an idempotency key. Do not silently overwrite an input or a newer prediction. If computation finishes but publication fails, record or expose that distinction.
4. **Provenance.** Record the model digest/version, input identities, output identities, signature/preprocessing version, provider/runtime settings, timings and error status. This is needed for debugging and eventual RL reproducibility.
5. **Authorization.** Check permission to invoke the model and read/write every resolved object. Model defaults must not grant access to data a caller could not read directly.
6. **Disconnects and recovery.** Specify whether a disconnected synchronous request cancels work. Durable asynchronous jobs need persisted states, restart recovery and retention rules; an in-memory queue alone is insufficient.

The first release can stay synchronous and bounded. Add an explicit HTTP execution operation, preferably POST for new side-effecting inference calls, while preserving compatibility with existing API syntax as needed. Expose model readiness/signature and useful execution errors; distinguish missing input, invalid shape, unavailable model, overload and failed output publication.

### 3.4 Module ownership and operations

Keep validated blocks/storage in `jazz_elements`; place artifact/session management, tensor adapters and execution in `jazz_core`. Put endpoint manifests, aliases and run records in a small serving layer that can evolve independently of the unfinished semantic-model design. Make Bebop an optional compiler into this stable execution contract.

Introduce an explicit lifecycle: staged artifact → validated candidate → ready version → promoted alias → retired version. In-flight requests retain old versions during promotion. Garbage collection must respect those references and retained run history.

Provide queue/load/run/publish timings, failures, active sessions, memory use and model readiness. Bound inference separately from static app traffic so a large model cannot consume all request capacity. The current main starts Core, Bebop and ModelsAPI unconditionally before the HTTP API (`server/src/jazz_main/main.cpp:195–234`); as these components gain real dependencies, make optional compute availability an explicit service policy.

A suitable acceptance demonstration is one complete round trip: upload a validated tensor, bind it to an imported model, compare inference with a reference, publish an output tuple and run record, retrieve the result after restart, and repeat under concurrent model promotion and output conflict.

## 4. Pipelines, agents, RL, and the case for a monolith

### 4.1 These are three different investments

**Inference pipelines** connect preprocessing, several model invocations and postprocessing through typed tensor ports. This follows naturally from a storage-backed runner and is a good candidate for C++.

**Agents and policy rollout** add decisions, loops, state, external tools and trajectories. A narrow durable executor can fit Jazz, but external side effects make retry and recovery semantics much harder than tensor dataflow.

**RL learning** adds environment sampling, replay/on-policy batches, gradients, optimizer state, checkpoints, policy synchronization, evaluation and experiment management. Serving a policy is a useful RL component; implementing the learner is a separate subsystem.

ONNX Runtime has C/C++ training APIs, but requires training and optimizer graphs, checkpoint state and optionally an evaluation graph, generated through an offline Python step. Existing inference scaffolding does not make RL training nearly complete. Jazz has no training-session integration. [ORT training C/C++ APIs](https://onnxruntime.ai/docs/api/c/training_c_cpp_api.html)

The current higher modules remain research/design material: `NameSpace` has only construction/destruction, `Space` adds a map, and SemSpace explicitly leaves public/ETL interfaces undefined (`server/src/jazz_bebop/namespace.h:58–65`, `space.h:76–84`, `server/src/jazz_models/sem_space.h:77–86`). Treat their names as design freedom, not completed infrastructure to build an RL stack upon.

### 4.2 Six concrete advantages of an integrated backend

1. **Deployment simplicity:** one package and coordinated configuration for storage, apps and local inference. This is especially valuable offline, on an edge machine, or in a small private installation.
2. **Less data transport:** stored tensors can reach local execution without an HTTP round trip through an application process. The gain depends on tensor size and the copies the implementation actually avoids.
3. **Intermediate reuse:** stages can retain tensors in memory, reducing repeated serialization and storage writes.
4. **Unified versions and history:** model identity, input versions, results and execution records can share one consistent contract.
5. **Local scheduling control:** inference, preprocessing and rollout can share a deliberate resource budget and reduce fine-grained orchestration overhead.
6. **A complete application appliance:** a web app, its data, models and bounded workflow can be shipped and operated together.

These are potential advantages of the proposed implementation. The present storage getter copies blocks, output atomicity is not automatic, and integrated scheduling does not yet exist. Each advantage needs an acceptance test or benchmark.

Costs are also concrete: native model failures and out-of-memory conditions share a process with the storage/server; dependencies and upgrades become coupled; CPU/GPU contention can damage HTTP latency; scaling storage and inference independently becomes harder. One process does not automatically provide reliable jobs or transactional external actions. A single LMDB writer may also become a bottleneck for high-volume trajectory collection.

### 4.3 Compare against realistic alternatives

| Approach | What it offers | Main cost or limitation | Best fit |
| --- | --- | --- | --- |
| Jazz storage + small Python/ORT application | Fast model integration and access to the Python ML ecosystem | Another runtime and a storage/API boundary | Baseline implementation; changing research workloads. |
| Jazz storage + Triton service | Existing inference batching, model management and tensor-connected model pipelines | Operational footprint and storage-binding integration | Demanding multi-model/GPU serving. |
| Jazz + embedded Triton | Reuses substantial serving machinery in one process | Larger dependency surface and C API integration work | Alternative to owning a full custom scheduler. |
| Jazz + agent/RL framework | Existing workflow or learning machinery | More components and framework-specific state | Remote-tool agents, rapid experimentation, distributed RL. |
| Jazz + small custom C++ runtime | Direct storage semantics and compact, controlled execution | Jazz owns lifetime, scheduling, recovery and compatibility correctness | Bounded local inference and rollout products. |

Triton already supports [dynamic/sequence batching](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/user_guide/batcher.html), [model management](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/user_guide/model_management.html), and [ensembles that pass tensors between models](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/user_guide/ensemble_models.html). Its [in-process C API](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/customization_guide/inprocess_c_api.html) means that a single-process deployment is also available without writing all the inference-serving machinery. Jazz's distinct opportunity is the combination with its storage and application contract.

For agents, compare the proposed executor with a framework that already separates checkpointed workflow state from shared memory, such as [LangGraph's persistence model](https://docs.langchain.com/oss/python/langgraph/persistence). For RL, compare against infrastructure covering environment runners, learning and evaluation, such as [RLlib](https://docs.ray.io/en/latest/rllib/index.html). Those comparisons expose the work hidden behind a generic “pipeline” or “RL” label.

Python/ORT is also a fair performance baseline: using Python to invoke an optimized native runtime does not imply that its model kernels execute in Python. C++'s likely gains here are in data movement, orchestration and deployment control. For a large model dominated by accelerator work, or an agent waiting on remote services, those savings may be a small fraction of total latency.

Most locality benefits come from process topology rather than language. A Python process using native storage and tensor bindings can share many of them; the external Python baseline above deliberately includes the Jazz service boundary. Measure topology and language overhead separately.

### 4.4 What a small pipeline/agent layer should contain

Begin with a versioned declarative manifest: named nodes, typed input/output ports, explicit artifact versions and a DAG. Support only a few operations initially: read tensor, transform, run model and publish result. Validate the plan before starting, bound intermediate memory, and release tensors when their last consumer finishes. Keep direct execution APIs available so the manifest is an authoring convenience.

Add bounded branches/loops only after DAG execution works. Agent workflows then need durable execution IDs, checkpoints, cancellation, step/time/token/cost budgets, tool permissions, retry policies and idempotency keys. A recovered checkpoint must not blindly repeat an external payment, message or file mutation. Existing shell/file channels should not become an unrestricted execution mechanism for generated agent code.

A modular monolith is a reasonable default: a compact executable with explicit internal interfaces and optional external workers. Keep model execution, tool adapters and trainers behind interfaces that permit process isolation or replacement. This preserves the small deployment while leaving an escape path for risky code and specialized GPU/LLM serving.

### 4.5 A practical RL path

First make Jazz useful as a **policy server and trajectory store**. Persist observation, action, reward, next observation, termination versus truncation, timestep, episode identity and policy version; include environment versions, seeds and behavior-policy information when the algorithm needs them. Define retention, sampling and ingestion throughput requirements.

Train externally, publish immutable candidate policies, evaluate them, and atomically promote or roll back an active version. Keep learner checkpoints separate from exported inference artifacts. Runs in progress must record which policy they used; an alias changing midway through an episode needs an explicit policy.

Only implement an in-process learner after selecting a concrete algorithm and workload. A compact fixed-policy-search or small-model online-learning system might justify it. General distributed GPU training would demand a much larger investment and offers a weaker reason to share the web/storage process.

AI assistance can reduce the effort of wrappers, adapters, repetitive C++, tests and documentation. It does not remove ownership, concurrency, numerical validation, accelerator integration or recovery design. The findings in Chapter 1 illustrate why generating implementation quickly is different from establishing its reliability. Small contracts and independent behavioral checks become more valuable as code generation gets cheaper.

### 4.6 Recommended sequence and decision gate

1. **Harden the working product:** close the parser/storage/request-lifecycle issues and establish reliable HTTP integration tests.
2. **Implement a narrow ONNX runner:** approved CPU artifacts, owned tensors, controlled errors and bounded execution.
3. **Deliver storage-backed inference:** versioned bindings, consistent inputs, atomic result publication and provenance.
4. **Measure the integration benefit:** compare direct ORT, Jazz plus external Python/ORT, integrated Jazz/ORT, and Triton where relevant.
5. **Add a small pipeline layer** if representative workloads demonstrate useful deployment or performance gains.
6. **Add rollout/trajectory support**, preserving external training and worker interfaces. Decide on an in-process learner from measured requirements.

Measure cold/warm latency, p95/p99 latency, throughput, CPU, peak host/device memory, bytes copied, queue behavior, overload and recovery. Include small frequent models, large tensor inputs and a realistic multi-stage pipeline. Use the same model, provider and thread budgets for fair comparisons.

The strategic case is strongest if Jazz becomes a reliable compact backend for stored tensors plus local model execution. That is already a meaningful product. A general language, agent framework and RL learner should each earn their place through a concrete application and measurable benefit.

## Appendix: validation performed

- Read implementations, public interfaces and tests across `jazz_elements`, `jazz_main`, `jazz_core`, `jazz_bebop`, `jazz_models`, configuration/build templates and available uplift sketches.
- Built `tjazz` successfully in an isolated copy of `server/` using `make -j4 tjazz`; production code and repository data were not changed.
- Ran the full existing suite: **72/86 cases passed**, with the **14 environment-dependent failures** described above. This was not a clean suite pass. ONNX stub tests passing establish only their declared unimplemented behavior.
- Linked a focused test against the actual curl callback: two three-byte chunks returned a six-byte buffer containing `def\0\0\0`, confirming M5.
- Ran an ASan-instrumented focused parser case against the actual parser: confirmed stack-buffer overflow at `base_api.cpp:515`, write size 3,001, confirming M1.
- Reviewed other reported defects against their control flow and dependency contracts. Did not run a production daemon, a real ONNX inference, a broad fuzz campaign, power-loss tests, or a concurrency sanitizer campaign. No performance claims in this report come from a benchmark.
- Consulted the linked primary ONNX Runtime, NVIDIA, LangGraph and Ray documentation for external capabilities and architectural comparisons. Recommendations describe proposed work, not features already supplied by this checkout.
