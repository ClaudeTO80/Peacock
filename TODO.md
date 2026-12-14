# TODO

Versione corrente: **0.1.0**. Lo stato di ogni voce è riferito a questa versione.

## Fatto (0.1.0)

- [x] Struttura CMake con versione 0.1.0 e target `peacock_core`.
- [x] `peacock::EventLog`: append con `seq` monotono, persistenza su file, ack con compattazione atomica (file temporaneo + rename).
- [x] Stato `#state <last> <acked>` per non riavviare `seq` dopo un ack completo.
- [x] Escape dei payload su una sola riga.
- [x] Test unitari: 37 controlli, passati con GCC 13.3 (Debug `-Werror`, ASan + UBSan).
- [x] Submodule TK4CPP in `3rdParty/tk4cpp`.
- [x] Agente `peacock_agent` con `GET /health`, build con `-Werror`.

## Prossimi passi (agente, prototipo Linux)

- [x] Libreria HTTP: cpp-httplib v0.70.0 come submodule in `3rdParty/cpp-httplib`.
- [x] Endpoint `/health` con stato `UP`, verificato con curl (200, JSON corretto).
- [x] Stato `DRAINING` in `/health` durante lo shutdown: su SIGINT/SIGTERM `/health` risponde `DRAINING` per 2 s (valore iniziale, da calibrare), poi il listener si chiude.
- [x] Rifiuto di bind su porta occupata: cpp-httplib imposta `SO_REUSEPORT` su Linux e faceva partire due istanze sulla stessa porta. Ora `SO_REUSEADDR` via `set_socket_options`, e la seconda istanza esce con codice 1 (`cannot bind`); riavvio sulla stessa porta verificato.
- [x] TLS obbligatorio (OpenSSL): l'agente parte solo con `--cert` e `--key` (`SSLServer`), `HTTPLIB_REQUIRE_OPENSSL=ON`; HTTP in chiaro non riceve risposta. Verificato con certificato autofirmato di test.
- [x] Ammissione dei run idempotente sul `attemptId` (`POST /runs/{attemptId}/start`): lock di avvio `mkdir` nella cartella del tentativo, stato `ACCEPTED` persistito; un secondo comando risponde con lo stato esistente (200), un lock senza stato risponde 409, un id non valido 400. Verificato con 20 richieste concorrenti: un solo run ammesso.
- [x] Lancio del processo tramite il wrapper distaccato: `peacock_wrapper` possiede il job con `TK4CPP::Process`, l'agente lo avvia con `start_detached`, la richiesta di start è `{"command",...}` o `{"template",...}`. Verificato end-to-end con job reali (exit code, stdout, template con `inputArgs`). Un lancio fallito passa a `START_FAIL`. Limiti: output dei job su file senza limite di dimensione.
- [x] Invio degli eventi dal log al dispatcher, con un solo thread di invio che legge dall'ultimo `seq` confermato. Il log è scritto con `fsync` e ogni transizione viene registrata prima di essere applicata: se la scrittura dell'evento fallisce, lo stato non cambia. Il centrale è `peacock_central` (`src/central/`): `POST /events` con journal per agente, deduplica sul `seq`, rilevamento dei buchi, ack con `ackedSeq`.
- [x] Lock senza stato visibile come `ORPHANED_START` dopo timeout (`--orphan-timeout`, default 60 s, da calibrare); `GET /runs` elenca i tentativi. L'agente non sostituisce mai un orfano; lo sblocco richiede la dichiarazione dell'operatore.
- [x] Documento a parte sul formato dei file del wrapper (`docs/Peacock-wrapper-formato-file.md`), in stato di proposta da rivedere prima del codice.
- [x] Ricostruzione dello stato dai file dei wrapper (`peacock::recoverAttempt`): ordine di `docs/Peacock-wrapper-formato-file.md` sezione 6, pid riciclato riconosciuto dallo starttime, file corrotti segnalati e mai indovinati. Verificato su Linux con processo reale e figlio terminato; 34 controlli.
- [x] Collegamento della ricostruzione all'avvio: `reconcileRuns` riscrive lo stato in `RUNNING`, `TERMINATED`, `NOT_CONFIRMED` o `CORRUPT`; `TERMINATED` è finale. Verificato end-to-end con processo vivo, processo terminato e wrapper corrotto; secondo avvio senza modifiche.
- [x] Aggiornamento in tempo reale: un thread monitor riconcilia ogni `--poll-ms` (default 1000 ms, da calibrare). Misurato con poll 200 ms: RUNNING in 149–219 ms, TERMINATED in 140 ms, NOT_CONFIRMED in 225 ms (una prova per transizione, non statistica). Thread sanitizer: 0 segnalazioni.
- [x] Invio al centrale dei cambi di stato (oggi lo stato resta solo sul nodo agente).
- [x] Test di integrazione: crash dell'agente tra append e ack, riinvio, nessun evento perso o duplicato. Test: `tests/agent_events.sh` (consegna normale, risposte perse con `--drop-replies`, `SIGKILL` dell'agente con eventi in sospeso e centrale fermo). Test unitari del journal: `tests/event_journal_test.cpp`.
- [x] Test del cancel prima di `identity`: `tests/agent_cancel_early.sh` (202, `TERMINATED` / `KILLED_BY_REQUEST`, nessun processo residuo).
- [x] Wrapper in ritardo dopo un riavvio dell'agente con un tentativo `ACCEPTED` senza `identity`. Prima: il tentativo restava `ACCEPTED` per sempre (occupava uno slot) e, se il wrapper arrivava dopo, passava a `RUNNING` con il job vivo. Ora: `ACCEPTED` senza file diventa `START_FAIL` con `cancel_requested`; un `START_FAIL` non diventa mai `RUNNING`, e il suo job viene fermato. Test: `tests/agent_late_wrapper_restart.sh` (fallisce sul codice precedente) e `testFailedStartIsNeverReportedRunning`.

## Fatto dopo 0.1.0 (ramo `fix/agent-launch-durability`)

- [x] `RunRegistry::writeAtomically` delega a `writeFileAtomic`: `fsync` prima del rename. Lo stato non può più restare vuoto dopo una caduta di corrente. Non riprodotto con una caduta reale: la correzione deriva dalla lettura del codice.
- [x] Errori di `setState` nel monitor non più ignorati: un nuovo tentativo, poi messaggio su stderr con l'id del tentativo (`recordState`).
- [x] Lancio in ritardo: se il wrapper parte dopo i 5 s, l'agente scrive `cancel_requested` e il job termina (`TERMINATED`, `KILLED_BY_REQUEST`). Prima, il tentativo passava a `RUNNING` con il job ancora vivo. Test: `tests/agent_late_start.sh`, che fallisce senza la correzione.
- [x] Lancio fuori dal lock della coda: `planDispatch` sceglie sotto lock, `runLaunches` avvia i wrapper senza. Un `/cancel` durante un lancio lento risponde in 0,05 s (prima 5,0 s e `409`). Test: `tests/agent_responsive.sh`.
- [x] Test end-to-end dell'agente in `ctest`: coda con `--max-jobs 1`, cancel di job in coda e in esecuzione, riavvio con job in coda. Test: `tests/agent_e2e.sh`, che fallisce con il limite di slot ignorato.

## Decisioni sulla macchina a stati (da `docs/Peacock-macchina-a-stati.md`)

- [ ] P1: introdurre `ADMITTED` per la fase pre-queue, oggi scritta come `ACCEPTED`.
- [ ] P2: approvare `NOT_CONFIRMED`, `START_FAIL` e `CORRUPT` come stati ufficiali, con le regole della sezione 2 della specifica.
- [ ] P3: rinviare `STAGING` e `COLLECTING` al milestone dei file; non introdurre `CANCELLING`.
- [ ] P4: tabella di mapping `exitcode` → esito di run (`SUCCEEDED`, `APP_FAILURE`, `INFRA_FAILURE`, ...). I valori li decide l'operatore.
- [ ] P5: chiudere `CORRUPT` solo con dichiarazione dell'operatore.
- [ ] P6: modulo `Transitions` con `transition(stato, evento)` usato da tutti i punti di scrittura, e test di tabella su ogni coppia. Prima del dispatcher.
- [ ] P7: specifica della macchina a stati del dispatcher (sezione 6 della specifica), dopo l'approvazione di P1–P6.

## Coda sul nodo centrale (da `docs/Peacock-coda-centrale.md`)

- [x] Decisione: la coda dei run vive sul nodo centrale; l'agente ammette solo ciò che può lanciare subito.
- [x] Approvazione delle scelte della specifica (sezione 8), approvate in chat ("Ok tutte"): agente senza coda con `503 NO_CAPACITY`; template solo sul centrale; capacità per polling; `peacock_dispatch` verso il centrale; `runId` e `attemptId = <runId>-a<n>`; database `--runs-db` separato.
- [x] Fase A: registro dei run (`peacock::RunStore`, SQLite in `--runs-db`), `POST /runs`, `GET /runs/{runId}`, cancel, scheduler su un agente (`--agent`), agente senza coda con `503 NO_CAPACITY`. Test: `run_store` (47 controlli), `central_runs`, `agent_e2e`, `agent_failed_launch`, `dispatch_mtls`. Non ancora sul centrale: invecchiamento, backfill, prenotazione.
- [x] Stato `AGENT_REVOKED` per tentativi e run dell'agente revocato (`POST /revoke` in modalità `kid`): finale, nessun reinvio, il dispatch smette di inviare a quell'agente. Test: sezione 6 di `tests/central_runs.sh`.
- [x] Fase B: `GET /capacity` sull'agente, polling dal centrale, matching e ranking multi-agente. Test: `placement` (unitario), `central_fleet` (integrazione).
- [x] Fase C: retry globale (`--max-attempts`) e `DECLARED_DEAD` con l'operatore. Restano i retry per template e per job.

## Dipendenze da TK4CPP

Submodule fissato a `b0393e2` (su `main` di TK4CPP, verificato il 13 dicembre 2026 con `git ls-tree`). Il ramo `feature/process-peacock-integration`
non ha commit oltre `main`. Peacock include headers TK4CPP in `src/agent/main.cpp`, `src/wrapper/main.cpp` e `src/JobSpec.cpp`.

- [x] Modulo `Process`: su `b0393e2` esistono `identity()`, `probe_identity()`, `resource_usage()`, `child_exited()` e `ExitStatus::killed_by_request` (verificato nei sorgenti; usato dal wrapper e dall'agente).
- [x] Modulo `Process`: usato da `peacock_wrapper` e da `start_detached` dell'agente; verificati exit code, stdout e cancel marker con processi reali. Non verificati: job con molto output, processi con figli, Windows.
- [x] Modulo `JWT`: `Signer`/`Verifier` asimmetrici (EdDSA), `Verifier::removeKey`, `RevocationList` per `jti` (in memoria: il centrale la ricarica dal DB). In TK4CPP `main` a `6304d81`. Il modulo usa i traits nlohmann-json e non include picojson: con picojson si aveva una violazione ODR che rompeva la firma dei token in un programma che usa anche `TK4CPP::JSON`.
- [x] Modulo `Zip`: usa libzip (`find_package(libzip 1.11)` o vendored), non miniz. Il riferimento a miniz nelle note precedenti è errato.
- [ ] Modulo `Zip`: testare zip64 con un file da 5 GB.
- [ ] Modulo `JSON`: scegliere il backend per la serializzazione dei messaggi (JSONCPP, PICOJSON o NLOHMANN). Nota: con PICOJSON il modulo JWT non può coesistere nello stesso binario senza `PICOJSON_USE_INT64` coerente; oggi JWT non usa più picojson.
- [x] Chiuso in TK4CPP `b0393e2` (PR #2 più il branch `fix/start-detached-sigpipe-guard`, mergiato in `main`): il figlio chiude il capo di scrittura della pipe `gate`, e la scrittura del byte `g` è protetta da SIGPIPE. Regressione verificata da `process_tests` (54 test, 0 check falliti, 4 skipped). Il difetto era: il figlio prima di `exec` eredita il capo di scrittura della pipe `gate` e gli handler di segnale dell'agente. Se l'agente muore tra la `fork` e la scrittura del byte `g`, il figlio resta bloccato e ignora `SIGTERM`. Emerso con ASan su `agent_late_wrapper_restart`, che si blocca e lascia un processo orfano.

## Dispatcher

- [ ] Idempotenza sulla chiave `(agentId, seq)`.
- [ ] Ack con gap detection.
- [x] Specifica della macchina a stati dei tentativi: `docs/Peacock-macchina-a-stati.md` (bozza, da approvare).
- [ ] Specifica della macchina a stati dei run sul dispatcher, come specifica separata prima del codice.
- [x] Comando dell'operatore `DECLARED_DEAD` con attore e motivazione persistiti (`POST /agents/{id}/declare-dead`, tabella `dead_agents`).
- [x] Timeout di silenzio (`--silence-ms`, valore iniziale 2 ore). Da calibrare su run reali.
- [x] Matching macchina/job su sistema operativo, risorse e tag amministratore.
- [x] Ranking tra le macchine idonee: CPU meno carica, poi RAM libera maggiore.
- [ ] Retry a tre livelli (globale, template, job). Fatto il globale (`--max-attempts`); il rifiuto delle sottomissioni senza stima RAM c'è già dal parser dei template. Restano template e job.
- [ ] Politica di concorrenza e latenza del centrale, con benchmark su N agenti che inviano cambi di stato in tempo reale.

## Verifica risorse e template

- [ ] Verifica delle risorse prima del lancio: sistema operativo, RAM libera, spazio disco, programmi installati.
- [ ] Template di esecuzione con derivazione da altri template e stima RAM dichiarata nel template o fornita dall'utente.
- [ ] Storico dei picchi RAM per template effettivo, e uso della RAM misurata al posto di quella dichiarata nel calcolo della coda.

## Eventi e centrale (aggiunte)

- [x] Epoca del centrale: il database del ricevitore ha un'epoca (`epoch` nella directory dei journal), restituita in ogni risposta. Se cambia, l'agente invia uno snapshot degli stati attuali (`baseSeq` + stati) invece del log, e il journal riparte da `#base B`. Test: `tests/agent_events.sh`, scenario 5; unitari: `testRebaseStartsAfterBase`.
- [x] Ordine evento-stato: il log viene scritto prima dello stato (`logged_state` nella directory del tentativo). Dopo un crash, all'avvio e a ogni poll il monitor confronta `logged_state` con lo stato e ri-logga lo stato corrente se differiscono; un tentativo senza `logged_state` (precedente alla consegna) viene adottato senza invii. Test: scenario 4.
- [ ] Il centrale `peacock_central` è un ricevitore minimo: manca la coda, la macchina a stati dei run e la raccolta dei run. È il dispatcher completo, non ancora avviato.
- [ ] `--drop-replies` è un hook di test del centrale: resta nel binario, non va usato in produzione.
- [x] Perdita del DB dell'agente (non del centrale): se `events.log` viene cancellato, il `seq` ripartiva da 1 e il centrale rispondeva con un `ackedSeq` maggiore, causando errori ripetuti.
  Fatto: ogni log dell'agente ha un identificativo di stream (file `<events>.stream`). Il centrale salva lo stream per agente e rifiuta batch di un altro stream; con uno stream nuovo l'agente invia uno snapshot e il centrale riprende da quella base. Test: `tests/agent_events.sh`, scenario 6.
- [ ] Misura del throughput di consegna con molti agenti, e calibrazione della dimensione del batch (oggi 100 eventi per richiesta).
- [ ] Ogni poll del monitor rilegge `logged_state` di tutti i tentativi: da misurare con molti tentativi, eventualmente con un indice in memoria.

## Trasferimento file

- [ ] Upload e download a chunk da 5 MB con SHA-256 per chunk e hash complessivo nel manifest.
- [ ] Staging per `attemptId`, rinomina finale solo a file verificato.
- [ ] Controllo zip slip all'estrazione degli archivi.

## Decisioni aperte

- [x] Autenticazione reciproca tra dispatcher e agente, primo passo con mTLS: l'agente richiede `--client-ca` e rifiuta nell'handshake i client senza certificato firmato dal CA. Test: `tests/agent_mtls.sh`. Verificato con una mutazione che rimuove il CA: il test fallisce. Il client del dispatcher è `peacock_dispatch` (`src/dispatch/`), verificato da `tests/dispatch_mtls.sh`. Il dispatcher centrale con coda e raccolta dei run resta da fare. Il segreto condiviso non è previsto.
- [ ] Autorizzazione per identità del client: oggi basta che il certificato sia firmato dal CA. Un controllo sul soggetto o sul serial non è ancora implementato.
- [ ] Gestore di licenze (FlexLM, RLM, Sentinel) e punto del checkout.
- [ ] Shell dei comandi remoti su Windows: PowerShell o `cmd`.
- [ ] Rapporto con JobRunner: sostituto, livello superiore o progetto separato.
- [x] Stato `START_FAIL` per un lancio fallito: se il job non risulta avviato entro 5 s il tentativo passa a `START_FAIL`; un retry sullo stesso `attemptId` ritorna `START_FAIL` senza rilanciare. Da approvare nel documento di design.
- [x] Endpoint `POST /runs/{attemptId}/cancel` per job `ACCEPTED` o `RUNNING`: scrive `cancel_requested`, il wrapper termina il job con `KILLED_BY_REQUEST`. `409` per stati terminali, `404` per id inesistenti. Il caso "cancel prima di `identity`" non ha test automatici.
- [x] Coda dei job (branch `feature/queue`): ammissione in `QUEUED` con `attempt.json`; lancio dal monitor con `--max-jobs`; punteggio = `priority` + attesa / `--aging-minutes`; memoria con `ramMb` (obbligatorio nel template) e margine max(10%, 1 GiB); backfill e prenotazione dopo `--reserve-after-minutes`; `cancel` su `QUEUED` → `CANCELLED` senza lancio; coda ripresa dopo riavvio. Verificato: unit test (`queue`) e scenario HTTPS con max-jobs 1, cancel in coda, rifiuto `ramMb` eccessivo, riavvio con job in coda.
- [ ] Coda: calibrare `--aging-minutes`, `--reserve-after-minutes` e il margine di memoria su carico reale. Non verificato: più agenti, prenotazione in scenario lungo, `ramMb` misurato invece che dichiarato.
- [x] Lock della coda non tenuto durante i lanci (vedi "Fatto dopo 0.1.0").
- [x] Coda: i lanci restano sequenziali nel thread monitor, per scelta. Costo misurato: 5,6–5,7 s per il job valido dietro un lancio fallito (`tests/agent_launch_backlog.sh`). Controllo: `START_FAIL` libera lo slot, verificato anche con un mutante. Da ricalibrare se molti job falliscono in serie.
- [x] Escape per `{`/`}` letterali nei template: `{{` e `}}` valgono una graffa letterale, una `}` isolata è rifiutata. Test in `job_spec_test.cpp` (esc/1, esc/2, esc/3).

## Qualità e rilascio

- [x] Build con Clang 19 e libstdc++ in Debug, `-Werror`: `ctest` 12/12, ASan + UBSan 12/12, ThreadSanitizer 12/12 senza segnalazioni. I binari sono verificati strumentati (simboli `__asan_` e `__tsan_` presenti).
- [ ] Clang 18 non è utilizzabile con questo codice. Con libstdc++ 13 `std::expected` è disabilitato, perché Clang 18 definisce `__cpp_concepts` come `201907L` e libstdc++ richiede `202002L`. Con libc++ 18 manca `std::stop_token`, usato da `TK4CPP/Process.hpp`. Non è un bug di Peacock.
- [ ] Build con `libc++`: non riuscita. Il libc++ di Ubuntu per LLVM 18 e 19 definisce `_LIBCPP_HAS_NO_EXPERIMENTAL_STOP_TOKEN`, quindi `std::stop_token` manca. Da provare con LLVM 20 o con una libc++ compilata a parte. In alternativa, `TK4CPP::Process` potrebbe non usare `std::stop_token` per `run_sync`, ma è una modifica del submodule, da fare a monte.
- [ ] Build su Windows (non verificato).
- [ ] Regole di installazione e `PeacockConfig.cmake` con `find_package(Peacock)`.
- [ ] Test con GoogleTest, se si decide di adottarlo al posto dell'harness minimale.
- [ ] Benchmark dei trasferimenti secondo gli scenari del documento di design.

## Robustezza e test (aggiunte)

- [ ] Harness di iniezione di guasti: kill dell'agente e del wrapper in ogni fase del ciclo di vita del run.
- [ ] Test di integrazione multi-agente con dispatcher reale, non solo con client di test.
- [ ] Calibrazione misurata dei timeout (`DRAINING` 2 s, `--orphan-timeout` 60 s, `--poll-ms` 1000 ms, silenzio 2 ore) su run reali, con i dati nel documento di design.
- [ ] Test del wrapper e del cancel su Windows.

## Sicurezza

- [ ] Modello minimo delle minacce: chi può sottomettere run, chi riceve file, cosa può fare un agente compromesso.
- [ ] Gestione di chiavi e certificati: scadenza, rotazione e revoca.

## CLI e configurazione

- [ ] CLI per sottomissione, stato e cancel dei run (oggi solo endpoint HTTP).
- [ ] File di configurazione per template, macchine, retry e parametri di coda.

## Documentazione e CI

- [ ] Workflow CI con matrice GCC/Clang su Linux e Windows, e sanitizer come job separati.
- [x] README allineato allo stato del 13 dicembre 2026 (componenti, struttura, verifiche). Da ricontrollare a ogni merge.
- [ ] CHANGELOG e tag di release.

## Identità e revoca (in `main`, da `18cfbfb`)

- [x] Chiave per agente: `peacock::AgentIdentity` crea `agent.key` (Ed25519, PKCS8, 0600) una sola volta in `--identity-dir`; non sovrascrive una chiave esistente.
- [x] Enrollment: l'agente invia la chiave pubblica e una prova di possesso (token firmato con la chiave privata). Il centrale risponde 201 (registrata), 200 (già registrata con la stessa chiave), 403 (non ancora consentito dall'operatore: l'agente riprova ogni 2 s per 10 min), 409 (chiave diversa o agente revocato), 400 (prova o chiave non valida).
- [x] Operatore: `POST /allow` e `POST /revoke` richiedono il token amministratore (`--admin-token-file`), che gli agenti non ricevono. Senza, un agente con un certificato valido potrebbe revocare un altro agente.
- [x] Revoca per agente (`--revocation kid`): la chiave viene rimossa dal verificatore, e l'agente non può più registrarsi.
- [x] Revoca per token (`--revocation jti`): `{jti, expiresAt}` rifiuta quel solo token fino alla scadenza. Il centrale logga `jti` ed `exp` di ogni token accettato, perché l'operatore lo deve conoscere per revocarlo.
- [x] Denylist persistente su `TK4CPP::DB` (SQLite, `--db`): tabelle `allowed_agents`, `revoked_tokens`, `meta`. La modalità è salvata nel DB: un DB creato in una modalità viene rifiutato nell'altra.
- [x] Verifica: `tests/agent_trust.sh` (curl e openssl, firma i token da sé) e `tests/agent_events.sh` con l'agente reale. `ctest` Peacock 17 di 17.
- [ ] File di configurazione per il centrale e per l'agente (formato non ancora deciso: TOML, INI o JSON). Oggi tutto è via flag.
- [ ] Limite noto della modalità `jti`: un token revocato non ferma un agente che continua a emetterne di nuovi. Per bloccare un agente serve `kid`.
- [ ] Un agente revocato riceve 401 su `/events` e riprova all'infinito con il backoff del sender. Manca un codice di uscita o uno stato dedicato.
- [x] Il centrale rifiuta `/events` senza token (401). Gli script di test vecchi che non registrano l'agente sono stati aggiornati (`agent_events.sh`).
- [x] Submodule TK4CPP allineato a `b0393e2` (JWT con traits nlohmann, SIGPIPE guard in `start_detached`); `ctest` 17/17.
- [ ] Verifica ASan + UBSan e ThreadSanitizer dei nuovi file (`Identity.cpp`, `Trust.cpp`, `central/main.cpp`): non eseguita su questo ramo.
- [ ] Il server dell'agente parte prima dell'enrollment: le richieste di start arrivano anche mentre l'agente aspetta il consenso dell'operatore. Decidere se rifiutarle (`503`) fino all'enrollment o accettarle e tenere gli eventi in coda, come oggi.
- [ ] Il centrale logga il `jti` dei token accettati su stderr. Serve un formato stabile o un log strutturato per l'operatore che deve revocare un token.
