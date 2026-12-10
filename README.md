# Peacock

Dispatcher centrale per l'esecuzione di run su più macchine di lavoro, scritto in C++23.

**Versione:** 0.1.0 (prototipo iniziale)

## Stato attuale

Il progetto è nella prima fase. Il dispatcher e l'agente non sono ancora implementati.
Questa versione contiene solo il primo componente del design:

- `peacock::EventLog` — log di eventi persistente, append-only, con numeri di sequenza
  `seq` e acknowledgement. Un evento viene rimosso dal file solo dopo l'ack del
  dispatcher, così un evento non si perde dopo un crash o una caduta di rete.
- `peacock_agent` — agente minimale con l'endpoint `GET /health` in HTTPS, che risponde
  `{"state":"UP","version":"0.1.0"}` e, dopo SIGINT/SIGTERM, `DRAINING` per 2 s. Ascolta
  solo su `127.0.0.1` e richiede certificato e chiave. `POST /runs/{attemptId}/start` ammette un
  run in modo idempotente; `GET /runs` elenca i tentativi, con `ORPHANED_START` per i lock senza
  stato più vecchi di `--orphan-timeout`. Il lancio del processo non è ancora implementato. Non ha ancora JWT né
  invio di eventi.

- `peacock::recoverAttempt` e `reconcileRuns` — ricostruiscono lo stato dei tentativi dai file del
  wrapper (`identity`, `exitcode`), secondo `docs/Peacock-wrapper-formato-file.md`. All'avvio
  l'agente riscrive lo stato in `RUNNING`, `TERMINATED`, `NOT_CONFIRMED` o `CORRUPT`, e un
  thread monitor lo aggiorna ogni `--poll-ms` (default 1000) mentre l'agente è in esecuzione.

Il design completo è in `docs/Peacock-riepilogo-decisioni.md`.

## Dipendenze

- Compilatore con supporto C++23 e `std::expected` (verificato con GCC 13.3).
- CMake ≥ 3.23.
- Ninja (consigliato).
- [cpp-httplib](https://github.com/yhirose/cpp-httplib) v0.70.0, incluso come submodule in
  `3rdParty/cpp-httplib` e usato dall'agente.
- [TK4CPP](https://github.com/ClaudeTO80/tk4cpp), incluso come submodule in
  `3rdParty/tk4cpp`. **Non ancora usato dal codice di questa versione**: l'integrazione
  con i moduli Process, JWT, JSON e Zip arriverà con i componenti successivi.

## Clone

```sh
git clone --recurse-submodules https://github.com/ClaudeTO80/Peacock
# oppure, se il clone è già avvenuto senza submodule:
git submodule update --init --recursive
```

## Build e test

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Opzioni:

| Opzione | Default | Effetto |
|---|---|---|
| `PEACOCK_BUILD_TESTS` | `ON` | Compila i test unitari. |
| `PEACOCK_BUILD_AGENT` | `ON` | Compila l'agente `peacock_agent`. |

Esecuzione dell'agente:

```sh
# TLS obbligatorio: certificato e chiave PEM. La porta è opzionale, default 8080.
./build/peacock_agent 8080 --cert cert.pem --key key.pem [--runs-dir peacock-runs]
curl --cacert cert.pem https://127.0.0.1:8080/health
curl --cacert cert.pem -X POST https://127.0.0.1:8080/runs/att-1/start   # 202 la prima volta, poi 200
```

## Verifiche eseguite

| Configurazione | Risultato |
|---|---|
| GCC 13.3, Debug, `-Werror`, Ninja | build OK, 0 warning; `event_log`: 37 controlli, 0 falliti; `run_registry`: 46 controlli, 0 falliti; `attempt_recovery`: 63 controlli, 0 falliti |
| GCC 13.3, AddressSanitizer + UndefinedBehaviorSanitizer | `event_log`: 37 controlli; `run_registry`: 46; `attempt_recovery`: 63; tutti 0 falliti, nessun report |
| GCC 13.3, ThreadSanitizer | `run_registry` (incluso test di 16 start concorrenti sullo stesso `attemptId`): 46 controlli, 0 falliti; agente con monitor di stato: 0 segnalazioni |
| Agente, Debug, `-Werror`, HTTPS | `GET /health` 200 `UP`, poi `DRAINING` dopo SIGTERM e uscita 0; rotta sconosciuta 404; HTTP in chiaro senza risposta; `POST /runs/{attemptId}/start` 202, poi 200, 409 su lock senza stato, 400 su id non valido; 20 start concorrenti: una sola 202; porta occupata: uscita 1; argomenti non validi o certificato mancante: uscita 2 |

Non verificato: Clang, Windows, macOS, installazione del pacchetto (`find_package`) —
le regole di installazione non sono ancora scritte.

## Struttura

```
include/Peacock/EventLog.hpp   interfaccia pubblica
src/EventLog.cpp               implementazione
src/agent/main.cpp             agente (endpoint /health)
tests/event_log_test.cpp       test unitari (harness minimale, senza dipendenze)
docs/                          documento di design
3rdParty/cpp-httplib           submodule, tag v0.70.0
3rdParty/tk4cpp                submodule TK4CPP (non modificare)
```

## Licenza

Vedi `LICENSE`.
