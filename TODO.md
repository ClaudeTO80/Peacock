# TODO

Current version: **0.1.0**. The status of each item refers to this version.

## Activity log

Work done on the TK4CPP framework and on Peacock that affects this project. Commit hashes refer to
`ClaudeTO80/tk4cpp` (framework) and `ClaudeTO80/Peacock` (this repository).

### 2026-12-10, TK4CPP framework (all merged into `main`)

- [x] `Crypto` module: SHA-256 (one-shot and streaming), HMAC-SHA256, HKDF-SHA256, random bytes,
  constant-time comparison, secure wipe. Commit `ddd1d07`, 25 GoogleTest cases, verified with GCC 13.3
  (shared, static, `-Werror`, ASan + UBSan, installed consumer).
- [x] `JWT` uses `TK4CPP::Crypto` for HMAC, HKDF, random bytes, comparison and wipe. Commit `04965d1`.
  Verified: 46 of 46 as root, 48 of 48 unprivileged, timing 2 of 2, ASan + UBSan 45 of 45.
- [x] `Utility` (UUID v4, v6, v7) and `Scheduler` (execution-id nonce) take random bytes from
  `Crypto::randomBytes()` when the Crypto module is built (`TK4CPP_BUILD_CRYPTO=ON`); otherwise they keep
  `std::random_device`. Commits `e1c3901` and `25b877f`. Verified with GCC 13.3, shared, static and
  installed consumers, with and without Crypto. Not run: ASan on the Scheduler change, Windows, Clang.

### Peacock (this repository)

- [x] Peacock branding: logo, icon, favicons and the Doxygen project icon (commit `d42fe44`).
  The emblem is a raster extraction, not vector art.
- [x] Windows code paths for port exclusivity and the atomic log rename (commit `de47e1f`).
  Written, NOT compiled or run on Windows.

## Done (0.1.0)

- [x] CMake project with version 0.1.0 and target `peacock_core`.
- [x] `peacock::EventLog`: append with monotonic `seq`, file persistence, and atomic compaction on ack (temporary file + rename).
- [x] State line `#state <last> <acked>`, so numbering does not restart after a full ack.
- [x] Payload escaping so that one record fits on one line.
- [x] Unit tests: 37 checks, passing with GCC 13.3 (Debug `-Werror`, ASan + UBSan).
- [x] TK4CPP submodule in `3rdParty/tk4cpp`.
- [x] HTTP library: cpp-httplib v0.70.0 as a submodule in `3rdParty/cpp-httplib`.
- [x] `/health` endpoint returns `UP`, verified with curl (200, correct JSON).
- [x] TLS is mandatory with OpenSSL 3.0.13: `--cert` and `--key` are required, and plain HTTP gets no response.
- [x] JSON response built with `TK4CPP::JSON` (jsoncpp backend, nested submodules initialized).
- [x] Port already in use: `SO_REUSEPORT` is disabled with `set_socket_options` (httplib enables it by default, which would let two agents share a port). Verified: the second instance exits with 1.
- [x] Doxygen documentation for all sources, with `WARN_AS_ERROR`, behind the `PEACOCK_BUILD_DOCS` option.
- [x] Documentation translated to English.
- [x] Design decisions in English (`docs/design-decisions.md`) and the Crypto evaluation (`docs/crypto-module-evaluation.md`).

## Next steps (agent, Linux prototype)

- [ ] `DRAINING` state in `/health` during shutdown.
- [ ] `startRun` idempotent on `attemptId`, with a `mkdir` start lock in the attempt directory.
- [ ] Event sending from the log to the dispatcher, with a single sender thread that reads from the last confirmed `seq`.
- [ ] Rebuild the state from the wrapper files after an agent restart.
- [ ] Integration tests: agent crash between append and ack, resend, no event lost or duplicated.
- [ ] Automated tests for the HTTPS service (today it is verified manually with curl).
- [ ] Durability gap (open, found in review): `EventLog::append()` and `rewrite()` call `flush()`, which hands data to the OS but does not force it to disk. A power loss can lose the last records. Add `fsync` on POSIX (and `FlushFileBuffers` on Windows) before the rename and after each append.

## TK4CPP framework: pin and integration

- [x] `Crypto` module exists on TK4CPP `main` (the placeholder in `TK4CPP_KNOWN_MODULES` now has a directory).
- [x] The option A evaluation (`docs/crypto-module-evaluation.md`) is implemented in TK4CPP.
- [ ] Move the `3rdParty/tk4cpp` submodule from `2147923` (TK4CPP 1.7.0) to a commit on `main` at or after
  `25b877f`, so Peacock can use `Crypto`. Then rebuild and rerun `event_log` and the agent checks.
- [ ] Decide where Peacock uses `TK4CPP::Crypto`: per-chunk and whole-file SHA-256 for transfers, HMAC for
  the agent-dispatcher messages, and random identifiers (`attemptId`). Today Peacock links OpenSSL only
  through cpp-httplib.
- [ ] Verify Peacock with the Crypto module in the build (GCC 13.3, `-Werror`, ASan + UBSan). Not done yet.

## Dependencies on TK4CPP (to verify in the code)

- [ ] `JWT` module: supports only HS256 (from TK4CPP's `CLAUDE.md`), now computed through `TK4CPP::Crypto`. Check whether a `jti` denylist exists. If not, implement it.
- [ ] `Process` module: check the implementation of `ProcessPosix.cpp` and the P0 extensions in the design (`identity()`, `resource_usage()`, `child_exited()`, `killed_by_request`).
- [ ] `Zip` module: confirm that it uses libzip (not miniz, as an earlier note said), and test zip64 with a 5 GB file.
- [x] `JSON` module: used for the `/health` response, with the jsoncpp backend (default). Still to choose: backend and parsing for protocol messages.

## Dispatcher

- [ ] Idempotency on the key `(agentId, seq)`.
- [ ] Ack with gap detection.
- [ ] State machine for runs and attempts, as a separate specification before the code.
- [ ] Operator command `DECLARED_DEAD` with actor and reason persisted.
- [ ] Silence timeout (initial value 2 hours, to calibrate).

## File transfer

- [ ] Upload and download in 5 MB chunks, with SHA-256 per chunk and an overall hash in the manifest.
- [ ] Staging per `attemptId`; final rename only for a verified file.
- [ ] Zip-slip check when extracting archives.

## Open decisions

- [ ] Mutual authentication between dispatcher and agent: TLS certificate or shared secret.
- [ ] License manager (FlexLM, RLM, Sentinel) and where checkout happens.
- [ ] Remote command shell on Windows: PowerShell or `cmd`.
- [ ] Relationship with JobRunner: replacement, higher-level layer, or separate project.
- [ ] Logo: a vector version (SVG) from the designer. The current logo is a raster extraction, and its white circuit lines are transparent.

## Quality and release

- [ ] Build with Clang 18 and with `libc++` (not verified).
- [ ] Build on Windows (not verified), including the Windows code paths above and the Crypto module.
- [ ] Install rules and `PeacockConfig.cmake` with `find_package(Peacock)`.
- [ ] GoogleTest tests, if we decide to adopt it instead of the minimal harness.
- [ ] Transfer benchmarks following the scenarios in the design document.
- [ ] Publish the Doxygen HTML (today it is built locally only).
