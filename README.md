# Peacock

Dispatcher centrale per l'esecuzione di run su più macchine di lavoro, scritto in C++23.

**Versione:** 0.1.0 (prototipo)

## Stato attuale

Il progetto è nella fase di prototipo. Sul singolo nodo sono implementati l'agente, la
persistenza dello stato dei run e il lancio dei job tramite un wrapper distaccato. Il centrale
(`peacock_central`) riceve gli eventi e tiene la coda dei run: registra gli agenti con la loro chiave pubblica,
riceve gli eventi autenticati con un token e mantiene le revoche in un database. Il centrale invia i run a un agente, che non ha più una coda propria: se non ha capacità risponde `503`.
Non ancora implementati: più agenti, capacità per polling, retry e la macchina a stati del dispatcher.

Componenti presenti:

- `peacock::EventLog` — log di eventi persistente, append-only, con numeri di sequenza
  `seq` e acknowledgement. Un evento viene rimosso dal file solo dopo l'ack del
  dispatcher, così un evento non si perde dopo un crash o una caduta di rete.
- `peacock::RunRegistry` — stato dei tentativi (`attemptId`) con ammissione idempotente:
  lock di avvio `mkdir` nella cartella del tentativo e stato `ACCEPTED` persistito.
- `peacock::parseJobRequest` — interpreta il body della richiesta di start. Accetta solo
  template letti da file JSON (vedi sotto): nessun comando arriva dalla richiesta.
- `peacock_wrapper` — processo distaccato che possiede il job tramite `TK4CPP::Process`:
  scrive `identity`, attende il job, rileva il marcatore `cancel_requested` e scrive
  `exitcode` in modo atomico. Il formato dei file è in `docs/Peacock-wrapper-formato-file.md`.
- `peacock::recoverAttempt` e `reconcileRuns` — ricostruiscono lo stato dei tentativi dai
  file del wrapper. Stati possibili: `RUNNING`, `TERMINATED` (finale), `NOT_CONFIRMED`, `CORRUPT`.
  Un tentativo `ACCEPTED` senza `identity` né `exitcode` è un lancio non confermato (l'agente si è
  fermato prima che il wrapper scrivesse `identity`): riceve il marcatore `cancel_requested` e diventa
  `START_FAIL`. Un `START_FAIL` resta tale fino all'`exitcode`: se il suo job compare, viene fermato e non
  è mai riportato `RUNNING`. Test: `tests/agent_late_wrapper_restart.sh` e il caso `testFailedStartIsNeverReportedRunning`.
- `peacock_central` — ricevitore degli eventi, su `127.0.0.1`, con mutual TLS. Gestisce:
  - `POST /enroll` — un agente registra la sua chiave pubblica con una prova di possesso (token firmato
    con la chiave privata): `201` registrata, `200` già registrata con la stessa chiave, `403` non ancora
    consentito dall'operatore, `409` chiave diversa o agente revocato, `400` prova o chiave non valida;
  - `POST /allow` e `POST /revoke` — solo l'operatore, con `Authorization: Bearer` e il token letto da
    `--admin-token-file`. Gli agenti non ricevono questo token;
  - `POST /events` — eventi dell'agente, con `Authorization: Bearer <token>` (`401` se manca o non è valido);
  - `GET /health`;
  - `POST /runs` — invia un run con il template (`{"template":{"name","version"},"options","inputArgs"}`).
    Richiede `X-Submission-Id` (1–64 caratteri `[A-Za-z0-9_-]`) e il token dell'operatore: `202` creato,
    `200` già esistente per lo stesso id, `409` stesso id con un altro job, `400` richiesta non valida;
  - `GET /runs/{runId}` — stato del run e dei suoi tentativi (operatore; `404` se non esiste);
  - `POST /runs/{runId}/cancel` — operatore: `200` se il run era in coda (annullato senza toccare l'agente),
    `202` se è già stato inviato e l'annullamento è in corso, `409` se è finito, `404` se non esiste.
  - `POST /revoke` con `kid` revoca anche l'agente nel registro dei run: i suoi tentativi non finiti e i run
    `DISPATCHED` diventano `AGENT_REVOKED` (finale). Il job può continuare a girare sull'agente revocato; il run
    non viene rimandato altrove. I run `QUEUED` restano in coda e non vengono più inviati a quell'agente.
  Un ciclo di dispatch ogni `--dispatch-ms` manda i run in coda all'agente indicato con `--agent`, riprova
  le ammissioni non confermate con lo stesso `attemptId` (`<runId>-a<n>`) e inoltra gli annullamenti.
  La revoca è `kid` (default: si rimuove la chiave dell'agente, quindi tutti i suoi token smettono di valere)
  oppure `jti` (si rifiuta un singolo token per identificatore fino alla scadenza). La modalità è salvata nel
  database `--db` (SQLite): un database creato in una modalità viene rifiutato nell'altra.
- `peacock_dispatch` — client a riga di comando con mutual TLS. Con `--central` (e `--token-file`): `submit`, `status`,
  `cancel` sui run. Con `--agent`, per diagnosi: `health`, `runs`.
- `peacock_agent` — agente HTTPS che ascolta solo su `127.0.0.1`:
  - `GET /health` → `UP`, oppure `DRAINING` per 2 s dopo SIGINT/SIGTERM;
  - `POST /runs/{attemptId}/start` → body con la specifica già espansa (`{"command","args","workdir","ramMb","priority"}`,
    prodotta dal centrale). Ammette il tentativo in modo idempotente solo se può partire subito: `202` alla prima
    ammissione, `200` alle successive, `503` con `NO_CAPACITY` se non c'è slot o memoria (non si crea nulla e il
    centrale riprova), `400` se la specifica non è valida (anche `ramMb` oltre la capacità utile). Il lancio avviene
    al ciclo successivo del monitor; se il job non risulta avviato entro 5 s, il tentativo passa a `START_FAIL` e, se
    il wrapper arriva in ritardo, il job viene terminato;
  - `POST /runs/{attemptId}/cancel` → un job `QUEUED` passa a `CANCELLED` senza mai essere lanciato
    (`200`). Un job in stato `ACCEPTED` o `RUNNING` viene annullato: scrive il
    marcatore `cancel_requested`, il wrapper termina il job e lo stato diventa `TERMINATED` con
    `KILLED_BY_REQUEST`. Risposta `202`; `409` se il job è già terminato, in `START_FAIL` o senza
    stato; `404` se il tentativo non esiste;
  - `GET /runs` → elenco dei tentativi, con `ORPHANED_START` per i lock senza stato più
    vecchi di `--orphan-timeout`;
  - all'avvio riconcilia gli stati e un thread monitor li aggiorna ogni `--poll-ms`.

### Forma della richiesta di start

Il centrale riceve dall'operatore il riferimento a un template e lo espande; l'agente riceve solo la
specifica espansa, senza template. Il riferimento ha questa forma:

```json
{"template": {"name": "sim", "version": "1", "options": {"mesh": "fine"}, "inputArgs": ["in.dat"]}}
```

Il template è il file `<templates-dir>/<name>/<version>.json` del centrale, scritto dall'operatore. Sono
ammessi i membri `command`, `args`, `workdir` (opzionale, assoluto), `options` (valori di default)
e `allowInputArgs` (booleano, default `false`). Nessun altro membro è accettato.

Regole, pensate per impedire di sottomettere comandi non previsti:

- `ramMb` (obbligatorio, intero positivo in MiB) e `priority` (intero, default 0, tra −1000 e 1000) sono
  nel template: la richiesta non può cambiarli.
- Il programma (`command`) e la directory (`workdir`) vengono solo dal template. Un placeholder
  in `command` o `workdir` fa rifiutare il template.
- La richiesta può dare valori solo alle opzioni dichiarate nel template. Ogni `{chiave}` in `args`
  è sostituito dal valore; un valore che inizia con `-` o contiene NUL è rifiutato.
- `inputArgs` è accettato solo se il template ha `allowInputArgs: true`; ogni elemento non può
  iniziare con `-`. Gli elementi vanno in coda agli argomenti senza sostituzioni.
- Gli argomenti sono passati al programma come argv, mai attraverso una shell.
- In un template `{chiave}` è un segnaposto; `{{` e `}}` valgono una `{` e una `}` letterali; una `}` isolata
  fa rifiutare il template. Il valore inserito non viene riletto, quindi può contenere graffe.

Il `workdir` assente nel template significa la cartella del tentativo. Una richiesta con membri
sconosciuti, un template inesistente o una regola violata danno `400`, senza lasciare alcun lock (sul
centrale, `POST /runs`; l'agente risponde `400` a una specifica non valida).

I file scritti per ogni tentativo sono in `<runs-dir>/<attemptId>/`:

| File | Scritto da | Contenuto |
|---|---|---|
| `attempt.json` | agente | job ammesso (comando, argomenti, `ramMb`, `priority`, istante di ammissione) |
| `state` | agente | stato del tentativo |
| `identity` | wrapper | `v1 <pid> <starttime>` del job |
| `exitcode` | wrapper | `v1 <codice> <motivo>`, ultimo file scritto |
| `stdout.log`, `stderr.log` | wrapper | output del job |
| `wrapper.log` | agente (stderr del wrapper) | diagnostica del wrapper, non usata per lo stato |
| `cancel_requested` | endpoint `cancel` | marcatore: il wrapper termina il job |

Limiti noti:

- Un job che non parte entro 5 s viene chiuso come `START_FAIL`. Se il wrapper arriva dopo quel
  limite, l'agente scrive `cancel_requested` e il job viene terminato (`TERMINATED`, `KILLED_BY_REQUEST`):
  lo copre `tests/agent_late_start.sh`. Il tempo di conferma di 5 s resta da calibrare.
- Il cancel su un job appena ammesso, prima che il wrapper registri `identity`, è accettato (`202`); il
  job viene avviato e subito terminato. Lo copre `tests/agent_cancel_early.sh`.
- I lanci sono sequenziali nel thread monitor, scelta voluta: un job che non parte tiene il monitor
  fino a 5 s, e il job in coda dietro di lui parte con quel ritardo. Misurato prima della fase A con
  `tests/agent_launch_backlog.sh` (oggi `tests/agent_failed_launch.sh`):
  5,6–5,7 s dall'invio del job valido. Il controllo necessario è che il tentativo fallito liberi lo slot
  (`START_FAIL` non occupa capacità; un mutante che la conta blocca la coda, e il test lo rileva).
  Il lock della coda non viene più tenuto durante i lanci, quindi `/cancel` e `/start` restano rapidi
  (`tests/agent_responsive.sh`).
- Il tentativo ammesso resta in `QUEUED` solo fino al ciclo di lancio successivo; il suo stato è nei file,
  quindi sopravvive a un riavvio dell'agente. Vedi la sezione successiva.

### Coda e scheduling

La coda dei run è sul centrale (fase A: `src/central/RunStore.cpp`, tabelle `runs` e `attempts` nel database
`--runs-db`). L'ordine di invio è priorità decrescente, poi ordine di sottomissione. Un run passa a `DISPATCHED`
quando il centrale apre il tentativo `<runId>-a<n>` verso l'agente; se l'agente risponde `503 NO_CAPACITY` il
tentativo è chiuso come `REFUSED` e il run torna `QUEUED`. Un lancio fallito (`START_FAIL`) rimette il run in coda
fino a `--max-start-failures` tentativi (default 3), poi `INFRA`.

Fase B: il centrale tiene la capacità di ogni agente, letta con `GET /capacity` ogni `--capacity-ms` (default 2000).
Un run va sulla macchina idonea con il miglior ranking: sistema operativo e tag richiesti dal template
(`"requirements":{"os":"linux","tags":["gpu"]}`, non inviati all'agente), memoria e slot liberi, poi carico CPU
più basso, poi più RAM libera (`src/central/Placement.cpp`, testato da `placement`). Un run che nessun agente potrà
mai prendere è `QUEUED` con motivo `UNSATISFIABLE`; uno che aspetta spazio ha motivo `NO_CAPACITY`. Un agente che
non risponde per `--silence-ms` (default 2 ore) è `UNREACHABLE` e non riceve run.

Fase C: `--max-attempts` (default 3) limita i tentativi di un run. Un operatore può dichiarare morto un agente
`UNREACHABLE` con `POST /agents/{agentId}/declare-dead` (header `X-Operator`, motivazione nel corpo): i tentativi
non finiti di quell'agente diventano `DECLARED_DEAD` (finale), e ogni run che servivano torna `QUEUED` con un tentativo
in più, o `INFRA` se non ne ha più. Un agente raggiungibile non può essere dichiarato morto (`409`), perché il job
potrebbe girare ancora. Restano aperti: retry per template e per job, calibrazione dei timeout su carico reale.

Lo scheduler dell'agente (`src/Scheduler.cpp`, con i test `queue`) resta nel codice, ma con l'ammissione
solo-se-parte la coda dell'agente non accumula più job.

I valori di default sono ragionevoli ma non misurati. `ramMb` è una stima dichiarata dal template; l'agente non la
verifica a runtime.

- Gli eventi dell'agente vanno al centrale (`--central`), con chiave dell'agente generata al primo avvio
  in `--identity-dir` e registrata con l'enrollment; il server HTTP dell'agente parte prima dell'enrollment,
  quindi `/health` risponde anche mentre l'agente aspetta che l'operatore lo consenta.
- Lancio dal centrale: implementato in fase A, con un solo agente. Multi-agente, capacità per polling e retry: fasi B e C.
- Il design completo è in `docs/Peacock-riepilogo-decisioni.md`; le voci aperte sono in `TODO.md`.
- La specifica della macchina a stati del tentativo è in `docs/Peacock-macchina-a-stati.md` (bozza, in attesa di approvazione).

## Dipendenze

- Compilatore con supporto C++23 e `std::expected` (verificato con GCC 13.3).
- CMake ≥ 3.23.
- OpenSSL (obbligatorio: l'agente funziona solo in TLS).
- Ninja (consigliato).
- [cpp-httplib](https://github.com/yhirose/cpp-httplib) v0.70.0, submodule in
  `3rdParty/cpp-httplib`, usato dall'agente.
- [TK4CPP](https://github.com/ClaudeTO80/tk4cpp), submodule in `3rdParty/tk4cpp`, fissato al
  commit `b0393e2` (su `main` di TK4CPP). Da questo repository si usano i moduli **Process**
  (lancio dei job e del wrapper, identità dei processi), **JSON** (parsing, backend picojson),
  **JWT** (token EdDSA, verificatore, revoca), **Crypto** (chiavi Ed25519) e **DB** (registro di fiducia
  del centrale, SQLite tramite SOCI). Per il build servono questi sottomoduli annidati in TK4CPP:
  `git -C 3rdParty/tk4cpp submodule update --init 3rdParty/picojson 3rdParty/nlohmann-json 3rdParty/soci`,
  e `libsqlite3` di sistema. Non modificare il submodule.

## Clone

```sh
git clone --recurse-submodules https://github.com/ClaudeTO80/Peacock
# oppure, se il clone è già avvenuto senza submodule:
git submodule update --init --recursive
git -C 3rdParty/tk4cpp submodule update --init 3rdParty/picojson 3rdParty/nlohmann-json 3rdParty/soci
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
| `PEACOCK_BUILD_CENTRAL` | `ON` | Compila `peacock_central` (ricevitore con registro di fiducia). |
| `PEACOCK_BUILD_DISPATCH` | `ON` | Compila `peacock_dispatch`, il client. |

Esecuzione dell'agente (TLS obbligatorio con autenticazione reciproca: certificato e chiave PEM del
server, più il CA che firma i certificati dei client; `peacock_wrapper` deve essere nella stessa cartella
dell'agente). Un client senza certificato firmato da quel CA viene rifiutato nell'handshake:

```sh
./build/peacock_agent 8080 --cert cert.pem --key key.pem --client-ca client-ca.pem \
    [--runs-dir peacock-runs] \
    [--orphan-timeout SECONDS] [--poll-ms MILLISECONDS] \
    [--max-jobs N] [--aging-minutes M] [--reserve-after-minutes M]
curl --cacert cert.pem --cert client.pem --key client-key.pem https://127.0.0.1:8080/health
curl --cacert cert.pem --cert client.pem --key client-key.pem -X POST https://127.0.0.1:8080/runs/att-1/start \
     -H 'Content-Type: application/json' \
     -d '{"command":"/bin/echo","args":["ciao"],"ramMb":100}'   # 202, poi 200; 503 NO_CAPACITY se non c'è spazio
curl --cacert cert.pem --cert client.pem --key client-key.pem -X POST https://127.0.0.1:8080/runs/att-1/cancel  # 202 se in corso
```

Ricevitore degli eventi (porta predefinita 9443). Il token dell'operatore è un file di una riga:

```sh
./build/peacock_central 9443 --cert central.pem --key central-key.pem --client-ca client-ca.pem \
    --admin-token-file admin.token --db trust.db [--revocation kid|jti] [--journal-dir peacock-journal] \
    [--runs-db peacock-runs.db] [--templates-dir peacock-templates] \
    [--agent node-a=127.0.0.1:8080 [--agent node-b=127.0.0.1:8081 ...] --agent-ca cert.pem \
     --agent-cert central-client.pem --agent-key central-client-key.pem] \
    [--dispatch-ms 1000] [--capacity-ms 2000] [--silence-ms 7200000] [--max-attempts 3] [--max-start-failures 3]
# l'operatore consente un agente (409/403 finché non lo fa):
curl --cacert central.pem --cert operator.pem --key operator-key.pem -X POST https://127.0.0.1:9443/allow \
     -H "Authorization: Bearer $(cat admin.token)" -H 'Content-Type: application/json' -d '{"agentId":"node-a"}'
```

Il centrale invia i run all'agente con il certificato `--agent-cert`, che il CA passato all'agente con `--client-ca`
deve accettare. Il template è `<templates-dir>/<name>/<version>.json`, letto dal centrale. Esempio di sottomissione
(l'id di sottomissione rende ripetibile il comando; vedi la sezione del dispatcher):

```sh
./build/peacock_dispatch --central 127.0.0.1:9443 --token-file admin.token --ca central.pem \
    --cert operator.pem --key operator-key.pem submit sub-42 echo 1 --option 'greeting=ciao'
```

Agente che riceve dal centrale (i certificati `--central-*` sono quelli del client verso il centrale):

```sh
./build/peacock_agent 8080 --cert cert.pem --key key.pem --client-ca client-ca.pem \
    --agent-id node-a --central 127.0.0.1:9443 --central-ca central.pem \
    --central-cert agent.pem --central-key agent-key.pem [--identity-dir peacock-identity] \
    [--events-file peacock-events.log] [--tags gpu,fast-disk]
```

Il certificato del server deve avere `127.0.0.1` come SAN per essere accettato da curl su quell'indirizzo
(`-addext "subjectAltName=IP:127.0.0.1"` con `openssl req -x509`). Il certificato del client deve essere
firmato dal CA passato con `--client-ca` e avere `extendedKeyUsage = clientAuth`.

Il client del dispatcher è `peacock_dispatch`, con mutual TLS. Il corpo della risposta va su stdout. Codici di
uscita: `0` risposta 2xx, `1` risposta non 2xx (il corpo va su stderr), `2` riga di comando non valida o token
illeggibile, `3` server non raggiungibile o handshake TLS rifiutato (certificato del client non firmato dal CA del
server, o certificato del server non fidato).

Con `--central` (serve `--token-file` con il token dell'operatore):

```sh
./build/peacock_dispatch --central 127.0.0.1:9443 --token-file admin.token --ca central.pem \
    --cert operator.pem --key operator-key.pem submit sub-42 echo 1 --option 'greeting=ciao "mondo"' --input 'file.txt'
./build/peacock_dispatch --central 127.0.0.1:9443 --token-file admin.token --ca central.pem \
    --cert operator.pem --key operator-key.pem status run-<id>
./build/peacock_dispatch --central 127.0.0.1:9443 --token-file admin.token --ca central.pem \
    --cert operator.pem --key operator-key.pem cancel run-<id>
```

Con `--agent`, per diagnosi, senza token: `health` e `runs`.

## Verifiche eseguite

Verificato il 11 dicembre 2026 su GCC 13.3 (Ubuntu), sul ramo `feature/run-launch`. Le verifiche
del 12 dicembre 2026, sul ramo `fix/agent-launch-durability` (commit `2a3ffed`), sono nella riga
"Stato corrente" della tabella.

| Configurazione | Risultato |
|---|---|
| GCC 13.3, Debug, `-Werror`, Ninja | build OK; `ctest` 5/5 passati; `event_log`: 37 controlli; `run_registry`: 46; `attempt_recovery`: 63; `job_spec`: 31; tutti 0 falliti; `wrapper_smoke`: 4 gruppi di controlli sul wrapper |
| GCC 13.3, AddressSanitizer + UndefinedBehaviorSanitizer | build OK; `ctest` 5/5 passati, nessun report dei sanitizer; stessi conteggi dei test unitari |
| GCC 13.3, ThreadSanitizer | non rieseguito su questo ramo; l'ultima esecuzione risale al ramo precedente |
| Stato corrente, 12 dicembre 2026, `fix/agent-launch-durability` (`2a3ffed`) | GCC 13.3, Debug, `-Werror`: `ctest` 12/12 passati, con `agent_late_start`, `agent_responsive`, `agent_e2e`, `agent_cancel_early`, `agent_launch_backlog` e `agent_late_wrapper_restart`; `attempt_recovery`: 71 controlli, 0 falliti; GCC 13.3 con ASan + UBSan: `ctest` 12/12 passati, nessun report. `agent_e2e` è stato verificato anche su una copia senza il limite di slot: 7 controlli falliscono, come atteso. Il conteggio dei controlli delle suite unitarie non è rieseguito in questa riga |
| Stato corrente, 13 dicembre 2026, ramo `docs/macchina-a-stati` su `main` (`1823520`), TK4CPP `b0393e2`, GCC 13.3, Debug, `-Werror`, Ninja (eseguito per questa riga) | build OK senza warning; `ctest` 17/17 passati: sei test unitari (`event_log`, `run_registry`, `attempt_recovery`, `job_spec`, `queue`, `event_journal`), `wrapper_smoke` e dieci test di integrazione (`agent_late_start`, `agent_responsive`, `agent_e2e`, `agent_cancel_early`, `agent_launch_backlog`, `agent_late_wrapper_restart`, `agent_mtls`, `agent_events`, `agent_trust`, `dispatch_mtls`). ASan, UBSan e ThreadSanitizer non rieseguiti su questo ramo |
| 13 dicembre 2026, `main` (`e1f19c3`), TK4CPP `b0393e2`, GCC 13.3, Debug, Ninja | build OK; `ctest` 17/17 passati, compresi `agent_events` (agente reale, enrollment e token su `/events`, consegna con risposte perse e riavvii), `agent_trust` (enrollment, token falsi → `401`, revoca `kid` e `jti` che sopravvive ai riavvii, DB con modalità diversa rifiutato) e `dispatch_mtls`. Non rieseguiti ASan e ThreadSanitizer su questo ramo |
| 13 dicembre 2026, ramo `feat/coda-centrale-fase-a` (da `main` `3bb2be6`), TK4CPP `b0393e2`, GCC 13.3, Debug, `-Werror`, Ninja (eseguito per questa riga) | build OK senza warning; `ctest` 19/19 passati, con i nuovi `run_store` (47 controlli, 0 falliti), `central_runs` (sottomissione idempotente e conflitto `409`; con un solo slot il secondo run riceve `503 NO_CAPACITY`, resta in coda e parte quando il primo finisce; annullamento in coda e in esecuzione; riavvio del centrale con stati conservati; `404` e `409`), `agent_failed_launch` e `dispatch_mtls` riscritto per il client. ASan, UBSan e ThreadSanitizer non rieseguiti su questo ramo |
| 14 dicembre 2026, ramo `feat/coda-fase-b-c` (da `feat/agente-revocato`), GCC 13.3, Debug, `-Werror`, Ninja, build pulita | build OK senza warning; `ctest` 21/21 passati, con i nuovi `placement` (17 controlli, 0 falliti) e `central_fleet` (due agenti: tag e sistema operativo, `UNSATISFIABLE`, `NO_CAPACITY`, agente spento, `declare-dead` rifiutato su agente raggiungibile, retry su altro agente; ripetuto quattro volte senza instabilità); `central_runs` con la nuova sintassi `--agent ID=HOST:PORT`. ASan, UBSan e ThreadSanitizer non rieseguiti |
| Agente end-to-end, HTTPS, certificato con SAN `127.0.0.1` | richieste dirette, `workdir` nella richiesta, opzione con `-`, `inputArgs` non ammessi → `400`; job da template con `exit 2` → `v1 2 EXITED` e stdout registrato; job lungo annullato con `cancel` → `v1 -15 KILLED_BY_REQUEST`, stato `TERMINATED`; secondo `cancel` → `409`; `cancel` su id inesistente → `404`; template con comando inesistente → `500` dopo 5 s e stato `START_FAIL` (versione precedente alla coda: con la coda la risposta è `202` e il fallimento compare come `START_FAIL`, file poi rinominato in `tests/agent_failed_launch.sh`); retry sullo stesso id → `200` senza rilancio; `cancel` su `START_FAIL` → `409`; nessun processo `sleep` residuo |
| Coda, unit (`queue`) | selezione per punteggio, FIFO a parità, slot, backfill, prenotazione, invecchiamento, contabilità della memoria, parsing di `/proc/meminfo`, round-trip di `attempt.json` |
| Clang 19, libstdc++, Debug, `-Werror` (verificato il 12 dicembre 2026) | build OK; `ctest` 12/12 passati; ASan + UBSan: `ctest` 12/12, nessun report; ThreadSanitizer: `ctest` 12/12, nessun report |
| Clang 18, libstdc++ o libc++ 18 | non compila: con libstdc++ 13 `std::expected` è disabilitato (`__cpp_concepts` 201907); con libc++ 18 manca `std::stop_token`, usato da `TK4CPP::Process` |
| Clang con libc++ 19 (pacchetto Ubuntu) | non compila: `std::stop_token` è disabilitato (`_LIBCPP_HAS_NO_EXPERIMENTAL_STOP_TOKEN`) |
| Agente end-to-end con coda, HTTPS, `--max-jobs 1` | un job in esecuzione e uno in coda: il secondo parte solo dopo il primo; `cancel` su `QUEUED` → `CANCELLED`, mai lanciato (nessun `identity`); `ramMb` oltre la capacità → `400`; riavvio con un job in coda: resta `QUEUED` e parte dopo l'annullamento di quello in esecuzione. Automatizzato in `tests/agent_e2e.sh` |

Non verificato: Clang, Windows, macOS, installazione del pacchetto (`find_package`) — le regole
di installazione non sono ancora scritte. Non verificato il comportamento di `start_detached` con
un job che produce molto output (il test usa output di poche righe).

## Struttura

```
include/Peacock/AgentClient.hpp     client HTTPS verso l'agente (usato da peacock_dispatch)
include/Peacock/AtomicFile.hpp      scrittura atomica dei file di stato
include/Peacock/AttemptRecovery.hpp ricostruzione dello stato dai file del wrapper
include/Peacock/AttemptSpec.hpp     `attempt.json`: il job ammesso, scritto prima dello stato QUEUED
include/Peacock/EventJournal.hpp    journal degli eventi verso il centrale (batch, stream, epoca)
include/Peacock/EventLog.hpp        log di eventi persistente, con seq e ack
include/Peacock/Identity.hpp        chiave dell'agente e prova di possesso per l'enrollment
include/Peacock/JobSpec.hpp         parsing della richiesta di start (da template)
include/Peacock/RunRegistry.hpp     registro dei tentativi, ammissione idempotente
include/Peacock/Scheduler.hpp       scelta dei job in coda (punteggio, slot, memoria, prenotazione)
include/Peacock/SystemMemory.hpp    MemTotal e MemAvailable da /proc/meminfo
include/Peacock/Trust.hpp           registro di fiducia del centrale (agenti, chiavi, revoche)
src/*.cpp                           implementazioni della libreria peacock_core
src/agent/main.cpp                  agente HTTPS
src/agent/EventSender.cpp           invio degli eventi al centrale: un thread, batch e riprese
src/agent/Identity.cpp              creazione della chiave e enrollment con il centrale
src/central/main.cpp                ricevitore degli eventi (mutual TLS, /enroll, /allow, /revoke, /events)
src/central/Trust.cpp               registro di fiducia su TK4CPP::DB e verificatore JWT
src/dispatch/main.cpp               peacock_dispatch: client a riga di comando
src/dispatch/AgentClient.cpp        chiamate HTTPS dal client verso l'agente
include/Peacock/RunStore.hpp         registro dei run e dei tentativi del centrale (fase A)
src/central/RunStore.cpp             registro su SQLite: run, tentativi, transizioni
src/wrapper/main.cpp                wrapper distaccato che possiede il job
tests/                              test unitari (harness minimale): event_log, run_registry, attempt_recovery,
                                    job_spec, queue, event_journal, run_store, placement; smoke test del wrapper (wrapper_smoke.sh);
                                    test di integrazione (script .sh): agent_late_start, agent_responsive, agent_e2e,
                                    agent_cancel_early, agent_failed_launch, agent_late_wrapper_restart, agent_events,
                                    agent_mtls, agent_trust, central_runs, central_fleet, dispatch_mtls
docs/                               documenti di design, formato dei file, specifica della macchina a stati
3rdParty/cpp-httplib                submodule, tag v0.70.0
3rdParty/tk4cpp                     submodule TK4CPP (non modificare)
```

## Licenza

Vedi `LICENSE`.
