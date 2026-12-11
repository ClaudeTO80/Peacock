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
- [ ] Lancio del processo tramite il wrapper distaccato: dipende dal modulo Process (estensioni P0 e `ProcessPosix.cpp`). Oggi l'ammissione non avvia nulla.
- [ ] Invio degli eventi dal log al dispatcher, con un solo thread di invio che legge dall'ultimo `seq` confermato.
- [x] Lock senza stato visibile come `ORPHANED_START` dopo timeout (`--orphan-timeout`, default 60 s, da calibrare); `GET /runs` elenca i tentativi. L'agente non sostituisce mai un orfano; lo sblocco richiede la dichiarazione dell'operatore.
- [x] Documento a parte sul formato dei file del wrapper (`docs/Peacock-wrapper-formato-file.md`), in stato di proposta da rivedere prima del codice.
- [x] Ricostruzione dello stato dai file dei wrapper (`peacock::recoverAttempt`): ordine di `docs/Peacock-wrapper-formato-file.md` sezione 6, pid riciclato riconosciuto dallo starttime, file corrotti segnalati e mai indovinati. Verificato su Linux con processo reale e figlio terminato; 34 controlli.
- [x] Collegamento della ricostruzione all'avvio: `reconcileRuns` riscrive lo stato in `RUNNING`, `TERMINATED`, `NOT_CONFIRMED` o `CORRUPT`; `TERMINATED` è finale. Verificato end-to-end con processo vivo, processo terminato e wrapper corrotto; secondo avvio senza modifiche.
- [x] Aggiornamento in tempo reale: un thread monitor riconcilia ogni `--poll-ms` (default 1000 ms, da calibrare). Misurato con poll 200 ms: RUNNING in 149–219 ms, TERMINATED in 140 ms, NOT_CONFIRMED in 225 ms (una prova per transizione, non statistica). Thread sanitizer: 0 segnalazioni.
- [ ] Invio al centrale dei cambi di stato (oggi lo stato resta solo sul nodo agente).
- [ ] Test di integrazione: crash dell'agente tra append e ack, riinvio, nessun evento perso o duplicato.

## Dipendenze da TK4CPP

Submodule fissato a `2147923` (su `main` di TK4CPP, verificato). Il ramo `feature/process-peacock-integration`
non ha commit oltre `main`. Nessun file di Peacock include ancora headers TK4CPP.

- [x] Modulo `Process`: su `2147923` esistono `identity()`, `probe_identity()`, `resource_usage()`, `child_exited()` e `ExitStatus::killed_by_request` (verificato nei sorgenti, non ancora usato da Peacock).
- [ ] Modulo `Process`: verificare il comportamento di `ProcessPosix.cpp` con un processo reale dentro Peacock, prima di integrarlo nel lancio dei run.
- [ ] Modulo `JWT`: su `2147923` supporta solo HS256 e non scrive né controlla `jti`. Manca una denylist di revoca: va implementata in TK4CPP prima dell'uso in Peacock.
- [x] Modulo `Zip`: usa libzip (`find_package(libzip 1.11)` o vendored), non miniz. Il riferimento a miniz nelle note precedenti è errato.
- [ ] Modulo `Zip`: testare zip64 con un file da 5 GB.
- [ ] Modulo `JSON`: scegliere il backend per la serializzazione dei messaggi (JSONCPP, PICOJSON o NLOHMANN).

## Dispatcher

- [ ] Idempotenza sulla chiave `(agentId, seq)`.
- [ ] Ack con gap detection.
- [ ] Macchina a stati dei run e dei tentativi, come specifica separata prima del codice.
- [ ] Comando dell'operatore `DECLARED_DEAD` con attore e motivazione persistiti.
- [ ] Timeout di silenzio (valore iniziale 2 ore, da calibrare).

## Trasferimento file

- [ ] Upload e download a chunk da 5 MB con SHA-256 per chunk e hash complessivo nel manifest.
- [ ] Staging per `attemptId`, rinomina finale solo a file verificato.
- [ ] Controllo zip slip all'estrazione degli archivi.

## Decisioni aperte

- [ ] Autenticazione reciproca tra dispatcher e agente: certificato TLS o segreto condiviso.
- [ ] Gestore di licenze (FlexLM, RLM, Sentinel) e punto del checkout.
- [ ] Shell dei comandi remoti su Windows: PowerShell o `cmd`.
- [ ] Rapporto con JobRunner: sostituto, livello superiore o progetto separato.

## Qualità e rilascio

- [ ] Build con Clang 18 e con `libc++` (non verificato).
- [ ] Build su Windows (non verificato).
- [ ] Regole di installazione e `PeacockConfig.cmake` con `find_package(Peacock)`.
- [ ] Test con GoogleTest, se si decide di adottarlo al posto dell'harness minimale.
- [ ] Benchmark dei trasferimenti secondo gli scenari del documento di design.
