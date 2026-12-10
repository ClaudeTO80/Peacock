# Peacock: design decisions

Date: 10 December 2026
Status: consolidates and partly amends the document of 9 December (`Peacock-conclusioni-chat.md`). Where the two contradict each other, this document prevails.

Legend: **[D]** decided · **[P]** proposed, to be confirmed · **[A]** open · **[V]** not verified

---

## 1. General architecture

- **[D]** A central dispatcher for runs across several machines, written in C++23 on the TK4CPP modules. CLI interface.
- **[D]** Each worker machine runs an **agent**: a lightweight HTTP server based on `httplib`, exchanging JSON messages.
- **[D]** The dispatcher sends commands to the agent (`startRun`, `cancel`, `upload`, etc.). The agent sends states to the dispatcher. Both directions are open.
- **[D]** No use of `ssh`/`scp` or PuTTY as a control channel. They remain possible only as manual diagnostic tools.
- **[D]** No SSH library in the framework.
- **[D]** The execution wrapper is detached: it owns the `Process`, writes `identity`, `exitcode`, and the `cancel_requested` marker. The dispatcher never keeps a `Process` alive; it reads the state from files and the database.
- **[D]** The wrapper survives a restart or a crash of the agent. On restart, the agent rebuilds the state from the wrapper files, not from its own memory.
- **[D]** Files on disk are the only source of truth for the state of a run on the remote machine.

## 2. Authentication

- **[D]** JWT, through the JWT module of TK4CPP.
- **[D]** TLS is mandatory on all connections, both of the dispatcher and of the agents. The JWT travels in every request.
- **[D]** The signing algorithm is fixed by the verifier, never read from the token header. No `alg: none`.
- **[D]** The `jti` and `exp` claims are mandatory.
- **[D]** Revocation to be implemented in the JWT module: a `jti` denylist on the dispatcher side, with entries that expire together with the token. The maximum token TTL is the limit of the denylist.
- **[P]** Short TTL (15–60 minutes) with renewal.
- **[A]** Mutual authentication: how the dispatcher proves its identity to the agents (TLS certificate, or a shared key/secret).
- **[V]** The JWT module has not been read: it is not verified which algorithms it supports, or whether it enforces the algorithm.

## 3. State and communication

- **[D]** Agents send run state changes and their own state in real time (for example `DRAINING` during shutdown).
- **[D]** Each event receives an increasing sequence number `seq`, assigned when it is written to the local log.
- **[D]** The local log is persistent. An event is deleted only after the dispatcher's acknowledgement. The buffer serves correctness, not just latency: a lost `SUCCEEDED` event would leave a run "in progress" forever.
- **[D]** The dispatcher is the authority on reachability: it makes periodic calls to `/health` on every agent and decides itself when an agent is `UNREACHABLE`. Pushed states serve latency, not liveness.
- **[P]** Periodic heartbeat (for example every 10 s), with `UNREACHABLE` after several consecutive misses, not after one (hysteresis).

### 3.1 Agent states

| State | Meaning |
|---|---|
| `UP` | Responds and accepts work. |
| `DRAINING` | Shutdown announced: no new runs, runs in progress continue. It is not death. |
| `UNREACHABLE` | No response to the dispatcher's calls, with the time since the last contact. |

### 3.2 Concurrency policy (agent)

- **[D/P]** A single send thread per agent, which reads the log from the last confirmed `seq`. No concurrent sending from the run threads.
- **[P]** Explicit timeout on every call (for example 2 s connection, 5 s response, to calibrate).
- **[P]** Retry with exponential backoff and jitter. After N consecutive failures, a fixed long interval.
- **[P]** The run threads are never blocked by sending.
- **[P]** A limit on the log size: exceeding it raises an alarm, not a silent loss.
- **[P]** A bounded thread pool for the HTTP server: the httplib default (one thread per connection) is not suitable for concurrent commands. The available options must be checked in the version used.

### 3.3 Concurrency policy (dispatcher)

- **[D/P]** Idempotency on the key `(agentId, seq)`: a repeated event is ignored.
- **[P]** Order: the events of a run are applied in `seq` order. A gap is reported in the ack, and the agent resends from the missing point.
- **[P]** Epoch: the dispatcher assigns an epoch identifier. If its database is lost, the epoch changes and the agent sends a **snapshot** built from the files, not the log.
- **[P]** Fast handlers: they validate, persist in batches in a short transaction, and reply with the ack. Heavy work is asynchronous.
- **[P]** A limited batch per request, to keep latency low under contention.

### 3.4 Coalescing rules

- Progress events (for example a percentage): only the last one may be kept.
- State transitions: no coalescing. Every transition must be kept.

### 3.5 Timestamps

- Ordering is decided by `seq`, not by the agent's clock.
- Durations are measured with a monotonic clock.

## 4. Commands and idempotency

- **[D]** `startRun`, `cancel`, and `upload` are synchronous calls with an explicit timeout.
- **[D]** Every mutating command is idempotent on the `attemptId`. If the response is lost, the dispatcher retries; the agent replies with the existing state, without creating a second process.
- **[D]** Remote start lock in the attempt directory. Linux: `mkdir`. Windows: a primitive to be defined in the per-OS template (for example exclusive file creation).
- **[D]** At-most-once guarantee per attempt; at-least-once per run.
- **[D]** Directories are per `attemptId`: a retry does not overwrite the previous one.

## 5. File transfer

- **[D]** Transfer goes through the same HTTP channel as the agent, for both upload and download, without `scp`/`pscp`.
- **[D]** 5 MB chunks for large files. Configurable.
- **[D]** Each chunk has a SHA-256; the file has an overall hash in the manifest.
- **[D]** Upload into a staging directory per `attemptId`. The rename to the final destination happens only when the file is complete and verified.
- **[D]** Resume from the reached offset (upload) and with `Range` (download).
- **[D]** A separate file-relay node is **not** planned for v1. It will be introduced only if a measurement justifies it.
- **[P]** A corrupted chunk is re-downloaded on its own, not the whole file.

### 5.1 Zip archives

- **[D]** Use of `TK4CPP::Zip` for packages of many small files.
- **[D]** Compression only for text (CSV, JSON, logs, readable inputs). Binaries that are already compressed are stored without compression (*store*).
- **[P]** Automatic rule: sampling of the first 64 KB, compressing the file only if the ratio is below a threshold to be measured.
- **[P]** Grouping of small files into bundles of about 5 MB, aligned with the chunks. A large file stays on its own.
- **[D]** Mandatory: zip-slip check on extraction. Paths containing `..`, absolute paths, or symlinks are rejected. Archives come from remote machines: they are untrusted input.
- **[P]** Integrity verified with SHA-256 in the manifest, not only with the CRC32 of the zip.
- **[V]** zip64 support in `TK4CPP::Zip`: considered likely, not verified. The minimum test is a 5 GB sparse file inserted in an archive, read back and compared via SHA-256. Streaming write must also be verified, without keeping the archive in RAM.
- **[A]** Creation of output archives on the agent: the cost must be measured on the real machine.

## 6. Liveness, timeouts, and recovery

- **[D]** Silence timeout for runs on an `UNREACHABLE` machine: 2 hours as an initial, generic value, to calibrate on the real fleet. It measures the silence since the last successful contact.
- **[D]** Retry only after **confirmed termination** of the previous attempt.
- **[D]** Confirmed termination, in order of preference:
  1. the wrapper has written `exitcode`;
  2. the machine is reachable and the process with the same identity (pid + starttime) no longer exists;
  3. explicit declaration by the operator.
- **[D]** Maximum number of attempts per run, with separate counters per outcome class. Proposal: 3.
- **[D]** Operator command to declare an unreachable attempt dead, with actor, reason, and date persisted. Without it, a fleet with a lost machine blocks runs forever.
- **[D]** Orphans: local resources remain reserved until reconciliation. Fencing by `attemptId` guarantees that only the promoted attempt writes the result.
- **[D]** On reconnection, the dispatcher immediately queries all attempts on the machine.

## 7. Licenses

- **[D]** No license manager for now. The design is generic and is specialized when a manager is chosen.
- **[P]** An abstract interface toward the license manager, with a reference implementation using an internal counter.
- **[A]** Which manager (for example FlexLM, RLM, Sentinel), and whether checkout happens in the program or in the script. This changes the structure of the state machine.
- **[A]** Rule for orphaned licenses: if the vendor's license manager releases them automatically when the client crashes, no accounting is needed on the Peacock side. To be verified for each product.

## 8. State machine

**Run:** `QUEUED → ACTIVE → SUCCEEDED | FAILED | CANCELLED` (only the last three are terminal).

- `UNSATISFIABLE` is not a state: it is a blocking reason on `QUEUED`, recomputed on every cycle.

**Attempt:** `CLAIMED → STAGING → LAUNCHING → RUNNING → COLLECTING → ENDED`, with `CANCELLING` from any active state.

**Outcomes of `ENDED`:** `SUCCEEDED`, `APP_FAILURE`, `RESOURCE_FAILURE`, `INFRA_FAILURE`, `CANCELLED`.

**Reachability:** an orthogonal flag, not a state.

Rules added by this discussion:
- `RUNNING → INFRA` only with confirmed termination, or with a silence timeout and operator intervention.
- `INFRA → QUEUED` (retry) only with confirmed termination and remaining attempts.
- New event `DECLARED_DEAD`, with actor and reason persisted.
- The transition is a pure function `(state, event) → state`. Every transition with a remote effect is preceded by writing the state to the database.
- **[P]** Specification of the state machine as a separate document, before writing the dispatcher.

## 9. Retry

| Outcome | Retry |
|---|---|
| `APP_FAILURE` | Generally no. |
| `RESOURCE_FAILURE` | Yes, with an increased estimate or on another machine. |
| `INFRA_FAILURE` | Yes, possibly excluding the machine that failed. |
| `CANCELLED` | No. |

Precedence: job > template > global.

## 10. Configuration, templates, and matching

Unchanged from the document of 9 December, with these notes:
- Templates derived with `extends`; a snapshot of the resolved template is taken at submission, with a hash.
- Machine requirements combined by conjunction (AND).
- Versions with a schema declared per attribute; no comparison as strings or semver.
- Three-valued logic for requirements (`UNDEFINED` with an explicit reason).
- RAM: an estimate declared in the template or supplied by the user. Missing in both: rejection at submission.
- RAM margin per machine, not aggregated (the values 10% and a 1 GB floor: not measured).
- Rank: increasing effective load, decreasing free RAM, identifier.
- Credentials kept out of configuration files: only paths to the keys.

## 11. Process: `TK4CPP::Process`

- **[V]** Only the header `modules/Process/include/TK4CPP/Process.hpp` has been read. The implementations (`ProcessPosix.cpp`, `ProcessWin32.cpp`) have not been read: the gaps listed come from the comments.
- **[P]** P0 extensions before the wrapper prototype: `identity()`, `killed_by_request`, `resource_usage()`, `child_exited()`, and a documentation fix (reference to an undeclared `shutdown()`).
- **[A]** Resource limits (P1) and graceful shutdown on Windows (P2) are deferred.

## 12. Benchmarks

A separate document, already described. Scenarios: 10,000 text files of 10 KB; 100 binary files of 10 MB; 1 binary file of 1 GB; 1,000 mixed files. Metrics: time, bytes transferred, number of requests, CPU, resume after an interruption in the middle. Decision rules must be fixed before execution. The current thresholds are hypotheses.

## 13. Open questions

1. Mutual authentication: TLS certificate or shared secret for the dispatcher?
2. License manager and checkout point (program or script).
3. Remote command shell on Windows: PowerShell or `cmd`. This changes the template.
4. Typical input and output size, even approximate, to calibrate chunks and grouping.
5. Maximum duration of an attempt, separate from the silence timeout.
6. Core limits: rate or affinity.
7. Relationship with JobRunner: replacement, higher-level layer, or separate project.
8. Study layer: when to introduce it and with which model.
9. Exact TK4CPP tag to use (the public repository and the project notes do not agree on the version).

## 14. Unverified claims

- JWT module: supported algorithms, expiry check, `jti` claim.
- `TK4CPP::Zip`: zip64, streaming writes.
- `httplib`: thread-pool options in the version used.
- Implementation of `TK4CPP::Process`.
- Proposed numeric values (timeouts, thresholds, margins, batches): no measurement performed.
- Behavior of HTCondor, SEE, and PuTTY on exit codes and quoting: not verified against the current documentation.

## 15. Next steps

1. Protocol draft: agent endpoints (`/health`, `/runs`, `/runs/{attemptId}/cancel`, `/files/...`), dispatcher endpoints (`/events`, `/ack`), JSON schema per message, error codes, idempotency rules.
2. State-machine specification as a separate document.
3. Module verification: JWT, Zip (zip64, streaming), JSON, Process (implementation).
4. Agent prototype on Linux: `/health`, idempotent `startRun`, event log with `seq` and ack.
5. Archive benchmarks on the test machine.
6. Windows wrapper prototype with a Job Object and a cancellation marker.
