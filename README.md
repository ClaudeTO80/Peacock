# Peacock

Dispatcher centrale per l'esecuzione di run su più macchine di lavoro, scritto in C++23.

**Versione:** 0.1.0 (prototipo)

## Stato attuale

Il progetto è nella fase di prototipo. Sul singolo nodo sono implementati l'agente, la
persistenza dello stato dei run e il lancio dei job tramite un wrapper distaccato; il
dispatcher centrale non è ancora implementato.

Componenti presenti:

- `peacock::EventLog` — log di eventi persistente, append-only, con numeri di sequenza
  `seq` e acknowledgement. Un evento viene rimosso dal file solo dopo l'ack del
  dispatcher, così un evento non si perde dopo un crash o una caduta di rete.
- `peacock::RunRegistry` — stato dei tentativi (`attemptId`) con ammissione idempotente:
  lock di avvio `mkdir` nella cartella del tentativo e stato `ACCEPTED` persistito.
- `peacock::parseJobRequest` — interpreta il body della richiesta di start, in forma diretta
  o da template (vedi sotto).
- `peacock_wrapper` — processo distaccato che possiede il job tramite `TK4CPP::Process`:
  scrive `identity`, attende il job, rileva il marcatore `cancel_requested` e scrive
  `exitcode` in modo atomico. Il formato dei file è in `docs/Peacock-wrapper-formato-file.md`.
- `peacock::recoverAttempt` e `reconcileRuns` — ricostruiscono lo stato dei tentativi dai
  file del wrapper. Stati possibili: `RUNNING`, `TERMINATED` (finale), `NOT_CONFIRMED`, `CORRUPT`.
- `peacock_agent` — agente HTTPS che ascolta solo su `127.0.0.1`:
  - `GET /health` → `UP`, oppure `DRAINING` per 2 s dopo SIGINT/SIGTERM;
  - `POST /runs/{attemptId}/start` → valida il body, ammette il tentativo in modo idempotente
    e avvia il wrapper. Risposta `202` alla prima ammissione, `200` alle successive (il job
    non viene rilanciato). Se il job non risulta avviato entro 5 s, risposta `500`;
  - `GET /runs` → elenco dei tentativi, con `ORPHANED_START` per i lock senza stato più
    vecchi di `--orphan-timeout`;
  - all'avvio riconcilia gli stati e un thread monitor li aggiorna ogni `--poll-ms`.

### Forma della richiesta di start

Diretta:

```json
{"command": "/usr/bin/solver", "args": ["--mesh", "fine"], "workdir": "/abs/dir"}
```

Da template, letto da `<templates-dir>/<name>/<version>.json`:

```json
{"template": {"name": "sim", "version": "1", "options": {"mesh": "fine"}, "inputArgs": ["in.dat"]}}
```

Il file del template contiene `command`, `args`, `workdir` (opzionale) e `options`, cioè i valori
di default. Ogni `{chiave}` in `command`, `args` e `workdir` viene sostituito dal valore dell'opzione;
la richiesta può sovrascrivere solo le opzioni dichiarate nel template. `inputArgs` viene aggiunto
in fondo agli argomenti senza sostituzioni. Non esiste un modo per scrivere un `{` o `}` letterale
in un template.

Il `workdir` assente significa la cartella del tentativo. Un `workdir` relativo, un membro sconosciuto
o un template inesistente danno `400`, senza lasciare alcun lock.

I file scritti per ogni tentativo sono in `<runs-dir>/<attemptId>/`:

| File | Scritto da | Contenuto |
|---|---|---|
| `state` | agente | stato del tentativo |
| `identity` | wrapper | `v1 <pid> <starttime>` del job |
| `exitcode` | wrapper | `v1 <codice> <motivo>`, ultimo file scritto |
| `stdout.log`, `stderr.log` | wrapper | output del job |
| `wrapper.log` | agente (stderr del wrapper) | diagnostica del wrapper, non usata per lo stato |
| `cancel_requested` | chiunque | marcatore: il wrapper termina il job. Nessun endpoint lo crea ancora |

Limiti noti:

- Un lancio fallito (comando inesistente, directory non valida) lascia il lock senza `identity`.
  Lo stesso `attemptId` non può essere rilanciato: il tentativo resta `ACCEPTED` e diventa
  `ORPHANED_START` dopo `--orphan-timeout`. Decidere quale stato assegnare a un lancio fallito
  richiede una decisione di design, non ancora presa.
- Non c'è ancora un endpoint per annullare un run.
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
  commit `2147923` (su `main` di TK4CPP). Da questo repository si usano i moduli **Process**
  (lancio dei job e del wrapper, identità dei processi) e **JSON** (parsing della richiesta, backend
  picojson). Il backend picojson è nel sottomodule annidato: va inizializzato con
  `git -C 3rdParty/tk4cpp submodule update --init 3rdParty/picojson`. Non modificare il submodule.

## Clone

```sh
git clone --recurse-submodules https://github.com/ClaudeTO80/Peacock
# oppure, se il clone è già avvenuto senza submodule:
git submodule update --init --recursive
git -C 3rdParty/tk4cpp submodule update --init 3rdParty/picojson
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
| `PEACOCK_BUILD_TESTS` | `ON` | Compila i test unitari e lo smoke test del wrapper. |
| `PEACOCK_BUILD_AGENT` | `ON` | Compila `peacock_agent` e `peacock_wrapper`. |

Esecuzione dell'agente (TLS obbligatorio, certificato e chiave PEM; `peacock_wrapper` deve essere
nella stessa cartella dell'agente):

```sh
./build/peacock_agent 8080 --cert cert.pem --key key.pem \
    [--runs-dir peacock-runs] [--templates-dir peacock-templates] \
    [--orphan-timeout SECONDS] [--poll-ms MILLISECONDS]
curl --cacert cert.pem https://127.0.0.1:8080/health
curl --cacert cert.pem -X POST https://127.0.0.1:8080/runs/att-1/start \
     -H 'Content-Type: application/json' \
     -d '{"command":"/bin/echo","args":["ciao"]}'          # 202, poi 200 alle richieste successive
```

Il certificato deve avere `127.0.0.1` come SAN per essere accettato da curl su quell'indirizzo
(`-addext "subjectAltName=IP:127.0.0.1"` con `openssl req -x509`).

## Verifiche eseguite

Verificato il 11 dicembre 2026 su GCC 13.3 (Ubuntu), sul ramo `feature/run-launch`.

| Configurazione | Risultato |
|---|---|
| GCC 13.3, Debug, `-Werror`, Ninja | build OK; `ctest` 5/5 passati; `event_log`: 37 controlli; `run_registry`: 46; `attempt_recovery`: 63; `job_spec`: 32; tutti 0 falliti; `wrapper_smoke`: 4 gruppi di controlli sul wrapper |
| GCC 13.3, AddressSanitizer + UndefinedBehaviorSanitizer | build OK; `ctest` 5/5 passati, nessun report dei sanitizer; stessi conteggi dei test unitari |
| GCC 13.3, ThreadSanitizer | non rieseguito su questo ramo; l'ultima esecuzione risale al ramo precedente |
| Agente end-to-end, HTTPS, certificato con SAN `127.0.0.1` | job diretto con `exit 7` → `exitcode` `v1 7 EXITED`, stdout registrato; job da template con `inputArgs` → `v1 0 EXITED`; `GET /runs` mostra `TERMINATED`; richiesta ripetuta → `200` senza secondo lancio; body non JSON, opzione sconosciuta, `workdir` relativo → `400` senza lock; comando inesistente → `500` dopo 5 s |

Non verificato: Clang, Windows, macOS, installazione del pacchetto (`find_package`) — le regole
di installazione non sono ancora scritte. Non verificato il comportamento di `start_detached` con
un job che produce molto output (il test usa output di poche righe).

## Struttura

```
include/Peacock/AtomicFile.hpp      scrittura atomica dei file di stato
include/Peacock/AttemptRecovery.hpp ricostruzione dello stato dai file del wrapper
include/Peacock/EventLog.hpp        log di eventi
include/Peacock/JobSpec.hpp         parsing della richiesta di start (diretta o da template)
include/Peacock/RunRegistry.hpp     registro dei tentativi, ammissione idempotente
src/agent/main.cpp                  agente HTTPS
src/wrapper/main.cpp                wrapper distaccato che possiede il job
tests/                              test unitari (harness minimale) e smoke test del wrapper
docs/                               documenti di design e formato dei file
3rdParty/cpp-httplib                submodule, tag v0.70.0
3rdParty/tk4cpp                     submodule TK4CPP (non modificare)
```

## Licenza

Vedi `LICENSE`.
