# Peacock

Dispatcher centrale per l'esecuzione di run su più macchine di lavoro, scritto in C++23.

**Versione:** 0.1.0 (prototipo)

## Stato attuale

Il progetto è nella fase di prototipo. È implementato l'agente sul singolo nodo, con
persistenza dello stato dei run; il dispatcher centrale non è ancora implementato.

Componenti presenti:

- `peacock::EventLog` — log di eventi persistente, append-only, con numeri di sequenza
  `seq` e acknowledgement. Un evento viene rimosso dal file solo dopo l'ack del
  dispatcher, così un evento non si perde dopo un crash o una caduta di rete.
- `peacock::RunRegistry` — stato dei tentativi (`attemptId`) con ammissione idempotente:
  lock di avvio `mkdir` nella cartella del tentativo e stato `ACCEPTED` persistito.
- `peacock::recoverAttempt` e `reconcileRuns` — ricostruiscono lo stato dei tentativi dai
  file del wrapper (`identity`, `exitcode`), secondo `docs/Peacock-wrapper-formato-file.md`.
  Stati possibili: `RUNNING`, `TERMINATED` (finale), `NOT_CONFIRMED`, `CORRUPT`.
- `peacock_agent` — agente HTTPS che ascolta solo su `127.0.0.1`:
  - `GET /health` → `UP`, oppure `DRAINING` per 2 s dopo SIGINT/SIGTERM;
  - `POST /runs/{attemptId}/start` → ammissione idempotente (`202` la prima volta, `200` poi);
  - `GET /runs` → elenco dei tentativi, con `ORPHANED_START` per i lock senza stato più
    vecchi di `--orphan-timeout`;
  - all'avvio riconcilia gli stati e un thread monitor li aggiorna ogni `--poll-ms`.

Limiti noti:

- Il lancio del processo del job **non è ancora implementato**: l'ammissione registra il run
  ma non avvia nulla.
- Non c'è ancora autenticazione (JWT) né invio degli eventi al dispatcher.
- Il design completo è in `docs/Peacock-riepilogo-decisioni.md`; le voci aperte sono in `TODO.md`.

## Dipendenze

- Compilatore con supporto C++23 e `std::expected` (verificato con GCC 13.3).
- CMake ≥ 3.23.
- OpenSSL (obbligatorio: l'agente funziona solo in TLS).
- Ninja (consigliato).
- [cpp-httplib](https://github.com/yhirose/cpp-httplib) v0.70.0, submodule in
  `3rdParty/cpp-httplib`, usato dall'agente.
- [TK4CPP](https://github.com/ClaudeTO80/tk4cpp), submodule in `3rdParty/tk4cpp`, fissato al
  commit `2147923`. **Non è ancora collegato in CMake**: nessun file di `src/`, `include/` o
  `tests/` include headers di TK4CPP. Il submodule serve per l'integrazione prevista con i moduli
  Process (identità del processo, risorse, stato di terminazione), JWT (autenticazione degli
  agenti), JSON e Zip (trasferimento dei file). Il commit fissato è su `main` di TK4CPP; non
  modificare il submodule da questo repository.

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

Esecuzione dell'agente (TLS obbligatorio, certificato e chiave PEM):

```sh
./build/peacock_agent 8080 --cert cert.pem --key key.pem [--runs-dir DIR] \
    [--orphan-timeout SECONDS] [--poll-ms MILLISECONDS]
curl --cacert cert.pem https://127.0.0.1:8080/health
curl --cacert cert.pem -X POST https://127.0.0.1:8080/runs/att-1/start   # 202, poi 200
```

Il certificato deve avere `127.0.0.1` come SAN per essere accettato da curl su quell'indirizzo
(`-addext "subjectAltName=IP:127.0.0.1"` con `openssl req -x509`).

## Verifiche eseguite

Verificato il 11 dicembre 2026 su GCC 13.3 (Ubuntu) con il ramo `main` a `56994d6`.

| Configurazione | Risultato |
|---|---|
| GCC 13.3, Debug, `-Werror`, Ninja | build OK; `ctest`: 3/3 passati; `event_log`: 37 controlli, 0 falliti; `run_registry`: 46 controlli, 0 falliti; `attempt_recovery`: 63 controlli, 0 falliti |
| GCC 13.3, AddressSanitizer + UndefinedBehaviorSanitizer | `event_log`: 37 controlli; `run_registry`: 46; `attempt_recovery`: 63; tutti 0 falliti, nessun report |
| GCC 13.3, ThreadSanitizer | `run_registry` (incluso test di 16 start concorrenti sullo stesso `attemptId`): 46 controlli, 0 falliti; agente con monitor di stato: 0 segnalazioni |
| Agente, Debug, HTTPS, certificato con SAN `127.0.0.1` | `GET /health` 200 `UP`; `DRAINING` dopo SIGTERM; rotta sconosciuta 404; HTTP in chiaro senza risposta; `POST /runs/{attemptId}/start` 202, poi 200; id non valido 400; 20 start concorrenti: una sola 202, le altre 200; porta occupata: uscita 1; argomenti non validi: uscita 2 |

Non verificato: Clang, Windows, macOS, installazione del pacchetto (`find_package`) — le regole
di installazione non sono ancora scritte. Non verificato nemmeno il lancio dei processi, che
non è ancora implementato.

## Struttura

```
include/Peacock/EventLog.hpp        log di eventi
include/Peacock/RunRegistry.hpp     registro dei tentativi, ammissione idempotente
include/Peacock/AttemptRecovery.hpp ricostruzione dello stato dai file del wrapper
src/                                implementazioni
src/agent/main.cpp                  agente HTTPS
tests/                              test unitari (harness minimale, senza dipendenze)
docs/                               documenti di design
3rdParty/cpp-httplib                submodule, tag v0.70.0
3rdParty/tk4cpp                     submodule TK4CPP (non modificare)
```

## Licenza

Vedi `LICENSE`.
