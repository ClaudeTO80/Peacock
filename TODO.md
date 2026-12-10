# TODO

Current version: **0.1.0**. The status of each item refers to this version.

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

## Next steps (agent, Linux prototype)

- [ ] `DRAINING` state in `/health` during shutdown.
- [ ] `startRun` idempotent on `attemptId`, with a `mkdir` start lock in the attempt directory.
- [ ] Event sending from the log to the dispatcher, with a single sender thread that reads from the last confirmed `seq`.
- [ ] Rebuild the state from the wrapper files after an agent restart.
- [ ] Integration tests: agent crash between append and ack, resend, no event lost or duplicated.
- [ ] Automated tests for the HTTPS service (today it is verified manually with curl).
- [x] Windows (code written, NOT compiled or run on Windows): the agent uses `SO_EXCLUSIVEADDRUSE` instead of `SO_REUSEADDR`; the event-log compaction uses `MoveFileExW` with `MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH`.
- [ ] Durability gap (open, found in review): `EventLog::append()` and `rewrite()` call `flush()`, which hands data to the OS but does not force it to disk. A power loss can lose the last records. Add `fsync` on POSIX (and `FlushFileBuffers` on Windows) before the rename and after each append.

## Crypto (to decide)

- [ ] Confirm option A (a `TK4CPP::Crypto` module with SHA-256, HMAC, HKDF, random bytes, constant-time comparison, and wipe) in `docs/crypto-module-evaluation.md`.
- [ ] The `Crypto` placeholder in TK4CPP's `TK4CPP_KNOWN_MODULES` has no directory: create the module or remove the name.
- [ ] After the Crypto module: make JWT delegate its primitives to it and rerun the JWT tests.

## Dependencies on TK4CPP (to verify in the code)

- [ ] `JWT` module: supports only HS256 (from TK4CPP's `CLAUDE.md`). Check whether a `jti` denylist exists. If not, implement it.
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

## Quality and release

- [ ] Build with Clang 18 and with `libc++` (not verified).
- [ ] Build on Windows (not verified).
- [ ] Install rules and `PeacockConfig.cmake` with `find_package(Peacock)`.
- [ ] GoogleTest tests, if we decide to adopt it instead of the minimal harness.
- [ ] Transfer benchmarks following the scenarios in the design document.
