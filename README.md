<p align="center">
  <img src="assets/branding/peacock-logo.png" width="420" alt="Peacock: open source C++ job scheduler">
</p>

# Peacock

Peacock is a central dispatcher that runs jobs on several worker machines, written in C++23 on top of the TK4CPP framework.

**Version:** 0.1.0 (initial prototype)

## Status

The project is in its first phase. The dispatcher is not implemented yet. This version contains the first components of the design, plus the agent skeleton:

- `peacock::EventLog`: a persistent, append-only event log with sequence numbers `seq` and acknowledgements. An event is removed from the file only after the dispatcher acknowledges it, so it is not lost after a crash or a network failure. See `include/Peacock/EventLog.hpp`.
- `peacock_agent`: an agent that serves `GET /health` over HTTPS and answers `{"state":"UP","version":"0.1.0"}`, with the JSON built by `TK4CPP::JSON`. TLS is mandatory: the agent requires `--cert` and `--key` and does not listen in plain HTTP. It listens only on `127.0.0.1`. It does not yet have JWT authentication, `startRun`, or event sending.

The full design is in [`docs/design-decisions.md`](docs/design-decisions.md). The evaluation of a shared `Crypto` module for TK4CPP is in [`docs/crypto-module-evaluation.md`](docs/crypto-module-evaluation.md). That module now exists on TK4CPP `main`, but this repository still pins the older TK4CPP 1.7.0 submodule and does not use it yet.

The open items, the history of the work and the decisions still to take are in [`TODO.md`](TODO.md).

## Dependencies

- A compiler with C++23 support and `std::expected`. Verified with GCC 13.3.
- CMake 3.23 or later.
- Ninja (recommended).
- OpenSSL 3.0 or later, required by httplib for TLS.
- [cpp-httplib](https://github.com/yhirose/cpp-httplib) v0.70.0, included as a submodule in `3rdParty/cpp-httplib` and used by the agent with OpenSSL.
- [TK4CPP](https://github.com/ClaudeTO80/tk4cpp), included as a submodule in `3rdParty/tk4cpp` (pinned at TK4CPP 1.7.0, commit `2147923`). Only the `JSON` module is built from it, with the jsoncpp backend. Its nested submodules are needed: `git submodule update --init --recursive`.
- Doxygen 1.9 or later, only for the `docs` target.

## Clone

```sh
git clone --recurse-submodules https://github.com/ClaudeTO80/Peacock
# or, if you already cloned without submodules:
git submodule update --init --recursive
```

## Build and test

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Options:

| Option | Default | Effect |
|---|---|---|
| `PEACOCK_BUILD_TESTS` | `ON` | Builds the unit tests. |
| `PEACOCK_BUILD_AGENT` | `ON` | Builds the `peacock_agent` executable. |
| `PEACOCK_BUILD_DOCS` | `OFF` | Adds the `docs` target (Doxygen HTML). Warnings are errors. |

### Running the agent

```sh
# TLS is mandatory: PEM certificate and key; the port is optional (default 8443)
./build/peacock_agent --cert cert.pem --key key.pem --port 8443
curl --cacert cert.pem https://127.0.0.1:8443/health
```

### Documentation

```sh
cmake -S . -B build -G Ninja -DPEACOCK_BUILD_DOCS=ON
cmake --build build --target docs
# open build/docs/html/index.html
```

## Verification

| Configuration | Result |
|---|---|
| GCC 13.3, Debug, `-Werror`, Ninja | Build OK with no warnings. `event_log`: 37 checks, 0 failures. |
| GCC 13.3, Debug, AddressSanitizer + UndefinedBehaviorSanitizer | `event_log`: 37 checks, 0 failures, no sanitizer report. |
| Agent, Debug, `-Werror`, GCC 13.3, OpenSSL 3.0.13 | `GET /health` over HTTPS: 200 with `{"state":"UP","version":"0.1.0"}`. Plain HTTP to the TLS port: no response. Unknown path: 404. Missing certificate: exit 3. Port 0: exit 2. Second instance on the same port: exit 1 (`cannot bind`). |
| Doxygen 1.9.8, `WARN_AS_ERROR` | Generation passes with no warnings. |

Not verified: Clang, Windows, macOS, and installation of the package (`find_package`). The install rules are not written yet.

## Layout

```
include/Peacock/EventLog.hpp   public interface of the event log
src/EventLog.cpp               event log implementation
src/agent/main.cpp             agent (HTTPS, /health endpoint)
tests/event_log_test.cpp       unit tests (minimal harness, no dependencies)
docs/design-decisions.md       design decisions
docs/crypto-module-evaluation.md  evaluation of a Crypto module for TK4CPP
docs/Doxyfile.in               Doxygen configuration template
docs/doxygen/                  Doxygen header (favicon links) and project icon
assets/branding/               logo, icon, favicon.ico, favicon PNGs, apple-touch-icon
3rdParty/cpp-httplib           submodule, tag v0.70.0
3rdParty/tk4cpp                TK4CPP submodule (do not modify)
TODO.md                        activity log, open items and decisions
```

## License

See `LICENSE`.
