# Peacock: coda sul nodo centrale

Data: 13 dicembre 2026
Stato: **[P] bozza. Il codice non parte prima dell'approvazione delle decisioni della sezione 8.**
Riferimenti: `docs/Peacock-riepilogo-decisioni.md` (sezioni 1, 3, 4, 8, 9, 10), `docs/Peacock-macchina-a-stati.md`,
`src/Scheduler.cpp`, `src/agent/main.cpp`, `src/central/main.cpp`.

Legenda: **[D]** decisa (anche dalla scelta "coda sul nodo centrale") · **[I]** implementata oggi ·
**[P]** proposta · **[A]** aperta.

---

## 1. Decisione

**[D]** La coda dei run vive sul nodo centrale. Il centrale decide quale run parte, su quale macchina, e in quale ordine.
L'agente non tiene più una coda globale: ammette un run solo se può lanciarlo subito, e rifiuta gli altri.

Conseguenze:
- Il punteggio (priorità + invecchiamento), la prenotazione e il backfill passano dall'agente al centrale.
- Il matching (sistema operativo, risorse, tag) e il ranking (CPU meno carica, RAM libera) sono fatti dal centrale.
- Lo stato `QUEUED` sull'agente sparisce: non esiste più una coda locale da riconciliare.

## 2. Stato attuale [I]

- Il centrale riceve solo `POST /enroll`, `/allow`, `/revoke`, `/events` e `GET /health`. Non conosce template, run né capacità delle macchine.
  Il suo database (`TK4CPP::DB`, SQLite) contiene solo `allowed_agents`, `revoked_tokens` e `meta`.
- L'agente ha `POST /runs/{attemptId}/start`, `POST /runs/{attemptId}/cancel` e `GET /runs`. Il template viene letto dal
  disco dell'agente (`--templates-dir`), quindi `ramMb` e `priority` sono noti solo lì.
- L'agente calcola la memoria libera da `/proc/meminfo` e la coda da `Scheduler.cpp`.
- Non c'è nessuna lettura del carico CPU: la regola di ranking "CPU meno carica" del design non è implementata.

## 3. Componenti

### 3.1 Sul centrale

- **Registro dei template** [P]: i template vivono nel centrale (directory `--templates-dir` del centrale).
  Alla sottomissione il centrale li risolve (`extends`) e salva uno snapshot con hash, come da design (sezione 10).
- **Registro dei run** [P]: SQLite, `TK4CPP::DB`, nel file `--runs-db`, separato dal registro di fiducia.
  - `runs(runId PK, templateName, templateVersion, snapshotJson, snapshotHash, ramMb, priority, submittedAt, state, reason, retries)`
  - `attempts(attemptId PK, runId FK, agentId, state, startedAt, endedAt, exitcode)`
  - `agent_capacity(agentId PK, os, cores, ramTotalMb, ramAvailableMb, cpuLoad, tags, reportedAt)`
- **Scheduler centrale** [P]: un solo thread. Ogni `--dispatch-ms` (proposta: 1000) sceglie i run `QUEUED` da inviare.
  La scelta è una funzione pura, come `selectDispatch` oggi, con gli stessi parametri (`--aging-minutes`, `--reserve-after-minutes`).
- **API di sottomissione** [P]: `POST /runs` (body: template e opzioni, come la richiesta di start di oggi). Risponde `202` con `runId`.
  Un `runId` ripetuto con lo stesso corpo risponde `200`; con corpo diverso, `409`.
- **Cancel** [P]: `POST /runs/{runId}/cancel`. Un run `QUEUED` passa a `CANCELLED` senza invii. Un run dispatchato
  inoltra `POST /runs/{attemptId}/cancel` all'agente.

### 3.2 Sull'agente

- **Start senza coda** [P]: `POST /runs/{attemptId}/start` riceve la spec espansa (comando, argomenti, `ramMb`, `priority`),
  non più un riferimento al template. Se il run entra ora in memoria e in uno slot, è ammesso (`202` la prima volta, `200` dopo).
  Altrimenti risponde `503` con `{"reason":"NO_CAPACITY"}`. Il `409` resta per `ORPHANED_START`, come oggi.
- **Capacità** [P]: nuovo endpoint `GET /capacity` con `ramTotalMb`, `ramAvailableMb`, `cores`, `cpuLoad` (media di un minuto da
  `/proc/loadavg`), `slotsFree` e `tags`. Il centrale lo interroga, vedi 5.
- **Eventi invariati** [I]: transizioni di stato al centrale tramite il log con `seq` già esistente.

## 4. Stati

### 4.1 Run (centrale) [P]

`QUEUED → DISPATCHED → SUCCEEDED | FAILED | CANCELLED | INFRA`, con `UNSATISFIABLE` come motivo di blocco su `QUEUED`, non stato
(come da design, sezione 8).

- `QUEUED`: in attesa; `reason` può essere `UNSATISFIABLE` (nessuna macchina idonea oggi) o `NO_CAPACITY`.
- `DISPATCHED`: un tentativo (`attempt`) è stato inviato a una macchina e non è ancora chiuso.
- Gli esiti finali dipendono dalla decisione P4 della specifica della macchina a stati, non ripetuta qui.
- Retry come da design (sezione 9): `INFRA → QUEUED` solo con terminazione confermata e tentativi residui.

### 4.2 Tentativo (agente)

Invariato rispetto a `docs/Peacock-macchina-a-stati.md`, con una differenza: non c'è più `QUEUED` sull'agente.
La sequenza diventa `ACCEPTED → RUNNING → TERMINATED`, più `START_FAIL`, `NOT_CONFIRMED` e `CORRUPT`. `CANCELLED` sull'agente
sparisce: un annullamento prima dell'identità diventa `TERMINATED` con `KILLED_BY_REQUEST`, come oggi per un job già ammesso.

## 5. Flussi

**Sottomissione.** Il client chiama `POST /runs`. Il centrale valida il template, risolve lo snapshot, scrive `runs` in stato `QUEUED`
e risponde `202`. Non chiama nessuna macchina.

**Dispatch.** Ogni `--dispatch-ms`:
1. il centrale legge le capacità in cache (sezione 5.1);
2. per ogni run `QUEUED`, filtra le macchine idonee: sistema operativo, tag, `ramAvailableMb − margine ≥ ramMb`, slot libero;
3. ordina le macchine idonee: `cpuLoad` crescente, poi `ramAvailableMb` decrescente, poi `agentId`;
4. crea il tentativo `attemptId = <runId>-a<n>` (con `n` = numero del tentativo), lo scrive come `DISPATCHED`, e invia `POST /runs/{attemptId}/start` all'agente;
5. la risposta guida il passo successivo:
   - `202` o `200`: il tentativo è ammesso, il run resta `DISPATCHED`;
   - `503 NO_CAPACITY`: il tentativo viene chiuso come `START_FAIL` senza identità (non riusato), il run torna `QUEUED`, e l'agente è escluso per questo tick;
   - timeout o errore di rete: il tentativo resta `DISPATCHED` in attesa; un nuovo invio con lo stesso `attemptId` è sicuro, perché l'agente è idempotente.

**Esecuzione e fine.** L'agente invia gli eventi di stato come oggi. Il centrale aggiorna `attempts` e, dagli stati del tentativo, il run.

**Cancel.** Vedi 3.1.

**Riavvio del centrale.** Tutto lo stato è nel database. Al riavvio, i run `DISPATCHED` vengono ricontrollati: si interroga
`GET /runs` dell'agente per `attemptId` e si riprende dallo stato reale.

### 5.1 Capacità: come le ottiene il centrale [P]

Il centrale interroga ogni agente a `GET /capacity` ogni `--capacity-ms` (proposta: 2000). È coerente con il design, dove il
centrale è l'autorità sulla raggiungibilità (sezione 3). Un agente che non risponde per più di `--silence-ms` (proposta: 2 ore, da
calibrare) è `UNREACHABLE`, e i suoi tentativi non si riassegnano finché non c'è terminazione confermata (sezione 6 del design).

## 6. Guasti

| Caso | Comportamento |
|---|---|
| Invio perso (timeout) | Il tentativo resta `DISPATCHED`; si reinvia lo stesso `attemptId`. L'agente risponde con lo stato esistente. |
| Agente spento durante un run | I suoi tentativi restano `DISPATCHED` fino a `UNREACHABLE` poi a silenzio oltre soglia; poi l'operatore decide (`DECLARED_DEAD`, design sezione 6). |
| Nessuna macchina idonea | Il run resta `QUEUED` con `reason = UNSATISFIABLE`. Timeout di attesa configurabile, `0` = infinito (decisione già presa nel design). |
| Centrale riavviato | Riprende da `runs` e `attempts`. Gli eventi già ricevuti sono deduplicati su `seq`, come oggi. |
| Database del centrale perso | Il centrale cambia epoca (già implementato); gli agenti mandano uno snapshot degli stati. |
| Doppia sottomissione | `runId` ripetuto con corpo uguale: `200`. Con corpo diverso: `409`. |

## 7. Concorrenza

- Un thread di scheduling nel centrale. Le richieste HTTP inseriscono run o leggono stato; non chiamano le macchine.
- Le chiamate agli agenti avvengono fuori dalla transazione del database, come oggi i lanci sono fuori dal lock della coda.
- Ogni cambio di stato è una transazione SQLite breve. La scrittura dell'intento (`DISPATCHED`) avviene prima dell'invio, come
  nella regola "scrivere lo stato prima dell'effetto remoto" del design (sezione 8).

## 8. Decisioni richieste

1. **Agente senza coda** [P]: l'agente rifiuta con `503 NO_CAPACITY` invece di accodare. *(Raccomando: sì. Un solo punto di decisione.)*
2. **Template solo sul centrale** [P]: l'agente riceve la spec espansa. Oggi lo legge dal proprio disco.
   *(Raccomando: sì. Un template modificato sul disco di un agente non può cambiare un run già sottomesso.)*
3. **Capacità per polling** [P]: il centrale interroga `GET /capacity`, non l'agente che invia. *(Raccomando: sì, coerente con il design.)*
4. **Client** [P]: `peacock_dispatch` parla con il centrale (`POST /runs`, `cancel`, `status`). L'accesso diretto all'agente resta
   solo per diagnosi. *(Raccomando: sì.)*
5. **Identificativi** [P]: `runId` generato dal centrale; `attemptId = <runId>-a<n>`. *(Raccomando: sì, un tentativo nuovo
   ha sempre un id nuovo, quindi il lock per `attemptId` resta valido.)*
6. **Database** [P]: file separato `--runs-db`. *(Raccomando: sì.)*
7. **Ordine di implementazione** [P]: fase A, registro dei run, `POST /runs` e scheduler su un solo agente; fase B, capacità e
   matching multi-agente; fase C, retry e `DECLARED_DEAD`. Ogni fase con i suoi test di integrazione.

## 9. Test previsti

- **Unitari**: selezione pura dei run e delle macchine (come `queue_test` oggi); ranking; `UNSATISFIABLE`; schema del database.
- **Integrazione**: centrale con due agenti; N run distribuiti; agente che risponde `503`; agente spento a metà run; riavvio del
  centrale con run in coda; doppia sottomissione; cancel di run `QUEUED` e `DISPATCHED`.
- **Fault injection**: il timeout del `POST /start` dopo che l'agente ha già ammesso il tentativo.

## 10. Cosa resta fuori da questa specifica

- Trasferimento file (sezione 5 del design): i file di input e output restano un milestone separato.
- Licenze: nessuna contabilità, come da design (sezione 7).
- Autorizzazione per identità del client: resta una voce aperta in TODO.

## 11. Note di implementazione della fase A

Queste precisazioni nascono dall'implementazione e completano la specifica approvata; dove differiscono, vale questa sezione.

- **Idempotenza della sottomissione.** `POST /runs` riceve l'id di sottomissione nell'header `X-Submission-Id`
  (1–64 caratteri `[A-Za-z0-9_-]`), non nel body: il body resta la richiesta di template, così la stessa
  richiesta si può ripetere senza cambiare il corpo. Stesso id e stesso job: `200` con il run esistente;
  stesso id con un altro job: `409`; nuovo id: `202`. Tutte le rotte dei run richiedono il token dell'operatore.
- **Numerazione dei tentativi.** Il tentativo è `<runId>-a<n>`, con `n` a partire da 1 per ogni run. Un tentativo
  chiuso come `REFUSED` (503) o `REJECTED` (400) resta nel registro, e il run ne apre un altro con `n + 1`.
- **Stato `QUEUED` sull'agente.** Sull'agente `QUEUED` è transitorio: il tentativo viene ammesso solo se può
  partire, quindi il lancio avviene al ciclo successivo del monitor. Il centrale non vede `QUEUED` dell'agente:
  vede solo `ACCEPTED`/`RUNNING`/`TERMINATED` e gli altri stati finali.
- **503 contro 409.** `503 NO_CAPACITY` dell'agente significa "riprova più tardi": il tentativo non è mai esistito
  sull'agente, il run torna `QUEUED`. `409` su `/start` significa un lock senza stato (`ORPHANED_START`): in questa
  fase il centrale lo tratta come errore e riprova lo stesso `attemptId`; la chiusura di questo caso è la fase C.
- **Cancel su un run mai ammesso.** Se l'agente risponde `404` a un cancel di un tentativo che il centrale
  considera inviato, il tentativo è chiuso come `CANCELLED`: l'agente non manderà alcun evento per lui.
- **Scheduling del centrale in fase A.** Ordine per priorità decrescente, poi per sottomissione. Non ancora:
  invecchiamento, backfill, prenotazione. Sono previsti con la fase B, quando i candidati diventano più agenti.
- **Esito del run.** Dopo `TERMINATED` il run è `TERMINATED` senza esito `SUCCEEDED`/`FAILED`: la mappa da
  `exitcode` all'esito è la decisione P4 della macchina a stati, ancora aperta.
- **Configurazione.** Il template è letto dal centrale (`--templates-dir`); l'agente non ha più `--templates-dir`.
  L'agente è collegato con `--agent HOST:PORT --agent-id ID` e i certificati `--agent-ca`, `--agent-cert`,
  `--agent-key`; `--dispatch-ms` (default 1000) e `--max-start-failures` (default 3).

- **Agente revocato.** Con la revoca `kid`, il centrale marca i tentativi non finiti dell'agente e i run
  `DISPATCHED` come `AGENT_REVOKED`, stato finale. Il run non viene rimandato a un altro agente: il job può
  ancora girare sull'agente revocato e non viene fermato dal centrale. I run `QUEUED` restano in coda.

## 12. Note di implementazione delle fasi B e C

- **Capacità.** Ogni agente risponde a `GET /capacity` con `os`, `cores`, `cpuLoad` (media di un minuto da
  `/proc/loadavg`), `ramTotalMb`, `ramFreeMb` (memoria libera dopo il margine e i job occupati: è il valore che
  l'ammissione confronta), `slotsFree` e `tags` (`--tags` sull'agente). Il centrale la chiede ogni `--capacity-ms`.
- **Requisiti.** Il template può dichiarare `"requirements":{"os","tags"}`. Il centrale li tiene; non sono inviati
  all'agente, la cui specifica resta la stessa.
- **Ranking.** Idoneità: agente raggiungibile, non revocato né dichiarato morto, sistema operativo e tag, slot libero,
  memoria libera. Ordine: `cpuLoad` crescente, `ramFreeMb` decrescente, `agentId`. Pura, senza I/O.
- **Motivi di attesa.** `UNSATISFIABLE` se nessun agente noto potrebbe mai prendere il run (sistema operativo, tag o
  memoria totale), `NO_CAPACITY` se aspetta spazio. Il motivo è letto con `GET /runs/{runId}`.
- **Scelta della macchina e rifiuti.** Un `503` di un agente chiude il tentativo come `REFUSED` e il run prova la
  macchina successiva nello stesso ciclo. Una macchina piena riceve `slotsFree = 0` nella vista del ciclo e nella
  flotta fino al prossimo poll, così non viene interrogata a ogni tick. Questo è più della regola della specifica
  (che rimette il run in coda al primo rifiuto): il run cerca prima le altre macchine idonee.
- **Silenzio.** `UNREACHABLE` dopo `--silence-ms` senza una risposta valida di capacità. I tentativi di un agente
  `UNREACHABLE` restano `DISPATCHED` e vengono rinviati con lo stesso `attemptId` se l'agente torna: non sono riassegnati.
- **Dichiarazione di morte.** `POST /agents/{agentId}/declare-dead` con header `X-Operator` (chi decide) e corpo
  `{"reason"}`. Rifiutata con `409` se l'agente ha risposto entro `--silence-ms`: la specifica chiede terminazione
  confermata prima di riassegnare, e un agente raggiungibile non si può verificare dal centrale. Il run passa a
  `QUEUED` con `retries + 1` se `retries + 1 < --max-attempts`, altrimenti a `INFRA`.
- **Cosa resta aperto.** Retry per template e per job; calibrazione dei timeout su carico reale; un agente
  dichiarato morto che riappare non viene riabilitato da nessun comando; la politica di concorrenza e la latenza con
  molti agenti non sono state misurate.
