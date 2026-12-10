# Peacock: riepilogo delle decisioni di design

Data: 10 dicembre 2026
Stato: integra e in parte modifica il documento del 9 dicembre (`Peacock-conclusioni-chat.md`). Dove c'è contraddizione, vale questo documento.

Legenda: **[D]** decisa · **[P]** proposta, da confermare · **[A]** aperta · **[V]** non verificata

---

## 1. Architettura generale

- **[D]** Dispatcher centrale di run su più macchine, scritto in C++23 sui moduli TK4CPP. Interfaccia CLI.
- **[D]** Ogni macchina di lavoro esegue un **agente**: server HTTP leggero basato su `httplib`, con scambio di messaggi JSON.
- **[D]** Il centrale invia comandi all'agente (`startRun`, `cancel`, `upload`, ecc.). L'agente invia gli stati al centrale. Entrambe le direzioni sono aperte.
- **[D]** Nessun uso di `ssh`/`scp` né di PuTTY come canale di controllo. Restano possibili solo come strumenti di diagnosi manuale.
- **[D]** Nessuna libreria SSH nel framework.
- **[D]** Il wrapper di esecuzione è distaccato: possiede il `Process`, scrive `identity`, `exitcode` e il marcatore `cancel_requested`. Il dispatcher non tiene mai un `Process` vivo, ma legge lo stato dai file e dal DB.
- **[D]** Il wrapper sopravvive a un riavvio o a una caduta dell'agente. Alla ripartenza, l'agente ricostruisce lo stato dai file dei wrapper, non dalla propria memoria.
- **[D]** I file su disco sono l'unica fonte di verità per lo stato di un run sulla macchina remota.

## 2. Autenticazione

- **[D]** JWT tramite il modulo JWT di TK4CPP.
- **[D]** TLS obbligatorio su tutte le connessioni, sia del centrale sia degli agenti. Il JWT viaggia in ogni richiesta.
- **[D]** Algoritmo di firma fissato dal verificatore, mai letto dall'header del token. Nessun `alg: none`.
- **[D]** Claim `jti` ed `exp` obbligatori.
- **[D]** Revoca da implementare nel modulo JWT: denylist di `jti` lato centrale, con voci che scadono insieme al token. TTL massimo del token come limite della denylist.
- **[P]** TTL corto (15–60 minuti) con rinnovo.
- **[A]** Autenticazione reciproca: come il centrale dimostra la propria identità agli agenti (certificato TLS, oppure chiave/segreto condiviso).
- **[V]** Il modulo JWT non è stato letto: non è verificato quali algoritmi supporti né se imponga l'algoritmo.

## 3. Stato e comunicazione

- **[D]** Gli agenti inviano in tempo reale i cambi di stato dei run e il proprio stato (es. `DRAINING` in shutdown).
- **[D]** Ogni evento riceve un numero di sequenza `seq` crescente, assegnato al momento della scrittura nel log locale.
- **[D]** Il log locale è persistente. Un evento viene eliminato solo dopo l'ack del centrale. Il buffer serve per la correttezza, non solo per la latenza: un evento `SUCCEEDED` perso lascerebbe un run "in corso" per sempre.
- **[D]** Il centrale è autorità sulla raggiungibilità: fa chiamate periodiche a `/health` su ogni agente e decide lui se è `UNREACHABLE`. Gli stati pushati servono per la latenza, non per la liveness.
- **[P]** Heartbeat periodico (es. ogni 10 s), con `UNREACHABLE` dopo più mancate consecutive, non dopo una sola (isteresi).

### 3.1 Stati dell'agente

| Stato | Significato |
|---|---|
| `UP` | Risponde e accetta lavoro. |
| `DRAINING` | Shutdown annunciato: nessun nuovo run, quelli in corso proseguono. Non è morte. |
| `UNREACHABLE` | Nessuna risposta alle chiamate del centrale, con tempo dall'ultimo contatto. |

### 3.2 Policy di concorrenza (agente)

- **[D/P]** Un solo thread di invio per agente, che legge il log dall'ultimo `seq` confermato. Nessun invio concorrente dai thread dei run.
- **[P]** Timeout esplicito su ogni chiamata (es. 2 s connessione, 5 s risposta, da calibrare).
- **[P]** Retry con backoff esponenziale e jitter. Dopo N fallimenti consecutivi, intervallo fisso lungo.
- **[P]** Il thread dei run non viene mai bloccato dall'invio.
- **[P]** Limite alla dimensione del log: il superamento genera un allarme, non una perdita silenziosa.
- **[P]** Pool di thread limitato per il server HTTP: il default `httplib` (un thread per connessione) non è adatto a comandi concorrenti. Le opzioni disponibili vanno verificate nella versione usata.

### 3.3 Policy di concorrenza (centrale)

- **[D/P]** Idempotenza sulla chiave `(agentId, seq)`: un evento ripetuto viene ignorato.
- **[P]** Ordine: gli eventi di un run si applicano nell'ordine di `seq`. Un gap viene segnalato nell'ack, e l'agente rispedisce dal punto mancante.
- **[P]** Epoca: il centrale assegna un identificatore di epoca. Se il suo DB viene perso, l'epoca cambia e l'agente invia uno **snapshot** ricavato dai file, non il log.
- **[P]** Handler veloci: validano, persistono in batch in una transazione breve, rispondono con l'ack. Il lavoro pesante è asincrono.
- **[P]** Batch limitato per richiesta, per tenere basse le latenze sotto contesa.

### 3.4 Regole di coalescenza

- Eventi di progresso (es. percentuale): si può tenere solo l'ultimo.
- Transizioni di stato: nessuna coalescenza. Ogni transizione va conservata.

### 3.5 Timestamp

- L'ordine si decide con `seq`, non con l'orologio dell'agente.
- Le durate si misurano con clock monotono.

## 4. Comandi e idempotenza

- **[D]** `startRun`, `cancel`, `upload` sono chiamate sincrone con timeout esplicito.
- **[D]** Ogni comando mutante è idempotente sul `attemptId`. Se la risposta si perde, il centrale rilancia; l'agente risponde con lo stato esistente, senza creare un secondo processo.
- **[D]** Lock di avvio remoto nella cartella del tentativo. Linux: `mkdir`. Windows: primitiva da definire nel template per OS (es. creazione esclusiva di file).
- **[D]** Garanzia at-most-once per tentativo; at-least-once per run.
- **[D]** Le cartelle sono per `attemptId`: un retry non sovrascrive il precedente.

## 5. Trasferimento dei file

- **[D]** Il trasferimento passa dallo stesso canale HTTP dell'agente, in upload e download, senza `scp`/`pscp`.
- **[D]** Chunk da **5 MB** per file grandi. Configurabile.
- **[D]** Ogni chunk ha SHA-256; il file ha un hash complessivo nel manifest.
- **[D]** Upload in una cartella di staging per `attemptId`. La rinomina nella destinazione finale avviene solo a file completo e verificato.
- **[D]** Ripartenza dall'offset raggiunto (upload) e con `Range` (download).
- **[D]** Il nodo di passaggio dei file separato **non** è previsto nella v1. Va introdotto solo se una misura lo giustifica.
- **[P]** Un chunk corrotto si riscarica da solo, non l'intero file.

### 5.1 Archivi zip

- **[D]** Uso di `TK4CPP::Zip` per i pacchetti di molti file piccoli.
- **[D]** Compressione solo per testo (CSV, JSON, log, input leggibili). I binari già compressi vengono salvati senza compressione (*store*).
- **[P]** Regola automatica: campionamento dei primi 64 KB, compressione del file solo se il rapporto è sotto una soglia da misurare.
- **[P]** Raggruppamento dei file piccoli in bundle di circa 5 MB, allineati ai chunk. Un file grande resta da solo.
- **[D]** Obbligatorio: controllo di *zip slip* all'estrazione. Percorsi con `..`, assoluti o symlink vengono rifiutati. Gli archivi arrivano da macchine remote: sono input non fidato.
- **[P]** Integrità verificata con SHA-256 nel manifest, non solo con il CRC32 dello zip.
- **[V]** Supporto zip64 in `TK4CPP::Zip`: ritenuto probabile, non verificato. Il test minimo è un file sparso da 5 GB inserito in un archivio, riletto e confrontato via SHA-256. Serve anche verificare la scrittura in streaming, senza tenere l'archivio in RAM.
- **[A]** Creazione degli archivi di output sull'agente: il costo va misurato sulla macchina reale.

## 6. Liveness, timeout e recupero

- **[D]** Timeout di silenzio per run su macchina `UNREACHABLE`: 2 ore come valore iniziale, generico, da calibrare sul parco reale. Misura il silenzio dall'ultimo contatto riuscito.
- **[D]** Retry solo dopo **terminazione confermata** del tentativo precedente.
- **[D]** Terminazione confermata, in ordine di preferenza:
  1. il wrapper ha scritto `exitcode`;
  2. la macchina è raggiungibile e il processo con la stessa identità (pid + starttime) non esiste più;
  3. dichiarazione esplicita dell'operatore.
- **[D]** Limite massimo di tentativi per run, con contatori separati per classe di esito. Proposta: 3.
- **[D]** Comando dell'operatore per dichiarare morto un tentativo irraggiungibile, con attore, motivazione e data persistiti. Senza questo, un parco con una macchina persa blocca i run per sempre.
- **[D]** Orfani: le risorse locali restano prenotate fino alla riconciliazione. Il fencing per `attemptId` garantisce che solo il tentativo promosso scriva il risultato.
- **[D]** Alla riconnessione, il centrale interroga subito tutti i tentativi della macchina.

## 7. Licenze

- **[D]** Nessun gestore di licenze per ora. Il design è generico e si specializza quando verrà scelto un gestore.
- **[P]** Interfaccia astratta verso il gestore di licenze, con un'implementazione di riferimento a contatore interno.
- **[A]** Quale gestore (es. FlexLM, RLM, Sentinel) e se il checkout avviene nel programma o nello script. Cambia la struttura della macchina a stati.
- **[A]** Regola per le licenze orfane: se il gestore del fornitore le libera da solo alla caduta del client, non serve contabilità lato Peacock. Va verificato per ogni prodotto.

## 8. Macchina a stati

**Run:** `QUEUED → ACTIVE → SUCCEEDED | FAILED | CANCELLED` (solo gli ultimi tre sono terminali).

- `UNSATISFIABLE` non è uno stato: è un motivo di blocco su `QUEUED`, ricalcolato a ogni ciclo.

**Tentativo:** `CLAIMED → STAGING → LAUNCHING → RUNNING → COLLECTING → ENDED`, con `CANCELLING` da qualsiasi stato attivo.

**Esiti di `ENDED`:** `SUCCEEDED`, `APP_FAILURE`, `RESOURCE_FAILURE`, `INFRA_FAILURE`, `CANCELLED`.

**Raggiungibilità:** flag ortogonale, non stato.

Regole aggiunte da questa discussione:
- `RUNNING → INFRA` solo con terminazione confermata, o con timeout di silenzio e intervento operatore.
- `INFRA → QUEUED` (retry) solo con terminazione confermata e tentativi residui.
- Nuovo evento `DECLARED_DEAD`, con attore e motivazione persistiti.
- La transizione è una funzione pura `(stato, evento) → stato`. Ogni transizione con effetto remoto è preceduta dalla scrittura dello stato nel DB.
- **[P]** Specifica della macchina a stati come documento separato, prima di scrivere il dispatcher.

## 9. Retry

| Esito | Retry |
|---|---|
| `APP_FAILURE` | Di norma no. |
| `RESOURCE_FAILURE` | Sì, con stima aumentata o su altra macchina. |
| `INFRA_FAILURE` | Sì, escludendo eventualmente la macchina che ha fallito. |
| `CANCELLED` | No. |

Precedenza: job > template > globale.

## 10. Configurazione, template e matching

Invariati rispetto al documento del 9 dicembre, con queste note:
- Template derivati con `extends`; snapshot del template risolto alla sottomissione, con hash.
- Requisiti di macchina in congiunzione (AND).
- Versioni con schema dichiarato per attributo; nessun confronto come stringa o semver.
- Logica a tre valori per i requisiti (`UNDEFINED` con motivo esplicito).
- RAM: stima dichiarata nel template o fornita dall'utente. Mancante in entrambi: rifiuto alla sottomissione.
- Margine RAM per macchina, non aggregato (valori 10% e pavimento 1 GB: non misurati).
- Rank: carico effettivo crescente, RAM libera decrescente, identificatore.
- Credenziali fuori dai file di configurazione: solo i percorsi alle chiavi.

## 11. Processo: `TK4CPP::Process`

- **[V]** Letto solo l'header `modules/Process/include/TK4CPP/Process.hpp`. Le implementazioni (`ProcessPosix.cpp`, `ProcessWin32.cpp`) non sono state lette: le lacune elencate sono ricavate dai commenti.
- **[P]** Estensioni P0 prima del prototipo del wrapper: `identity()`, `killed_by_request`, `resource_usage()`, `child_exited()`, correzione della documentazione (riferimento a `shutdown()` non dichiarato).
- **[A]** Limiti di risorse (P1) e arresto grazioso su Windows (P2) sono rinviati.

## 12. Benchmark

Documento separato, già descritto. Scenari: 10 000 file di testo da 10 KB; 100 file binari da 10 MB; 1 file binario da 1 GB; 1 000 file misti. Metriche: tempo, byte trasferiti, numero di richieste, CPU, ripartenza dopo interruzione a metà. Le regole di decisione vanno fissate prima dell'esecuzione. Le soglie attuali sono ipotesi.

## 13. Questioni aperte

1. Autenticazione reciproca: certificato TLS o segreto condiviso per il centrale?
2. Gestore di licenze e punto del checkout (programma o script).
3. Shell dei comandi remoti su Windows: PowerShell o `cmd`. Cambia il template.
4. Dimensione tipica di input e output, anche approssimata, per calibrare chunk e raggruppamento.
5. Timeout di durata massima del tentativo, separato dal timeout di silenzio.
6. Limiti dei core: rate o affinità.
7. Rapporto con JobRunner: sostituto, livello superiore o progetto separato.
8. Strato studio: quando introdurlo e con quale modello.
9. Tag preciso del framework da usare (il repository pubblico e le note di progetto non coincidono sulla versione).

## 14. Affermazioni non verificate

- Modulo JWT: algoritmi supportati, verifica della scadenza, claim `jti`.
- `TK4CPP::Zip`: zip64, scrittura in streaming.
- `httplib`: opzioni del pool di thread nella versione usata.
- Implementazione di `TK4CPP::Process`.
- Valori numerici proposti (timeout, soglie, margini, batch): nessuna misura eseguita.
- Comportamento di HTCondor, SEE, PuTTY su codici di uscita e quoting: non verificato nella documentazione attuale.

## 15. Prossimi passi

1. Bozza del protocollo: endpoint dell'agente (`/health`, `/runs`, `/runs/{attemptId}/cancel`, `/files/...`), endpoint del centrale (`/events`, `/ack`), schema JSON per messaggio, codici di errore, regole di idempotenza.
2. Specifica della macchina a stati come documento separato.
3. Verifica dei moduli: JWT, Zip (zip64, streaming), JSON, Process (implementazione).
4. Prototipo dell'agente su Linux: `/health`, `startRun` idempotente, log di eventi con `seq` e ack.
5. Benchmark degli archivi sulla macchina di prova.
6. Prototipo del wrapper su Windows con Job Object e marcatore di cancellazione.
