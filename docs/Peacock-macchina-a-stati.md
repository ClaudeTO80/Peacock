# Peacock: specifica della macchina a stati

Data: 13 dicembre 2026
Stato: **[P] bozza, da approvare prima di nuovo codice dispatcher.**
Riferimenti: `docs/Peacock-riepilogo-decisioni.md` (sezione 8), `docs/Peacock-wrapper-formato-file.md`,
`src/RunRegistry.cpp`, `src/AttemptRecovery.cpp`, `src/Scheduler.cpp`, `src/agent/main.cpp`.

Legenda: **[D]** decisa nel design · **[I]** implementata; verificata leggendo il sorgente, non eseguendo i test ·
**[P]** proposta, da confermare · **[A]** aperta, serve una decisione.

Questo documento descrive lo stato di ciò che esiste oggi, poi propone le modifiche. Non cambia il codice.

---

## 1. Livelli

Lo stato di un run esiste a tre livelli diversi, che non vanno confusi.

1. **Stato del tentativo sull'agente.** È il valore nel file `state` della cartella `<attemptId>`. [I]
   È persistito, scritto in modo atomico e con `fsync`. È l'unica fonte di verità locale per il tentativo.
2. **Evidenze del wrapper.** Sono i file `identity`, `cancel_requested` ed `exitcode`, scritti dal processo
   wrapper. [I] Non sono stati: l'agente li legge per ricostruire lo stato dopo un riavvio.
3. **Stato del run sul dispatcher (centrale).** È descritto dal design [D] ma non esiste ancora. [A] Sezione 6.

---

## 2. Stati del tentativo sull'agente [I]

| Stato | Significato | Persistito | Occupa slot | Chi lo scrive |
|---|---|---|---|---|
| `STARTING` | Cartella lock creata, ammissione in corso. Non c'è ancora un file `state`. | No (derivato: lock senza `state`, entro il timeout) | No | Derivato, non scritto |
| `ORPHANED_START` | Lock senza `state` oltre `--orphan-timeout` (60 s). Bloccante. | No (derivato) | No | Derivato. L'agente non lo sostituisce mai. |
| `ACCEPTED` | Ammesso, con due significati diversi (vedi A1). | Sì | Sì (solo nel secondo significato) | Admission; scheduler |
| `QUEUED` | Accettato, con `attempt.json`, in attesa di slot e memoria. | Sì | No | Handler `/start` |
| `RUNNING` | `identity` presente, processo verificato vivo. | Sì | Sì | Riconciliazione (avvio e monitor) |
| `NOT_CONFIRMED` | `identity` presente, nessun `exitcode`, processo non più verificabile. | Sì | Sì | Riconciliazione |
| `TERMINATED` | `exitcode` valido presente. **Finale.** | Sì | No | Riconciliazione |
| `START_FAIL` | Lancio fallito o non confermato. Non diventa mai `RUNNING`. | Sì | No | Scheduler, riconciliazione |
| `CANCELLED` | Annullato in `QUEUED`; nessun wrapper creato. **Finale.** | Sì | No | Handler `/cancel` |
| `CORRUPT` | Un file del wrapper non si legge o non è valido. | Sì | No | Riconciliazione |

Note di codice:
- `occupiesSlot()` in `src/agent/main.cpp` conta come occupati solo `ACCEPTED`, `RUNNING` e `NOT_CONFIRMED`.
- La ricostruzione (`recoverAttempt`) distingue: `exitcode` valido → `TERMINATED`; `exitcode` invalido → `CORRUPT`;
  nessun `identity` né `exitcode` → `NotStarted`; `identity` non valido → `CORRUPT`; pid vivo con starttime uguale
  → `RUNNING`; altrimenti `NOT_CONFIRMED`. Un pid riciclato (stesso pid, starttime diverso) non è il nostro processo.

---

## 3. Transizioni [I]

Ogni transizione è scritta sotto `g_queueMutex`. Dove conta l'ordine, è indicato.

| # | Da | A | Evento | Guardia | Ordine di scrittura |
|---|---|---|---|---|---|
| T0 | — | `STARTING` | `POST /runs/{id}/start`, prima richiesta | `mkdir` del lock riuscito | lock, poi `state` |
| T1 | `STARTING` | `ACCEPTED` | admission completata | — | `state` |
| T2 | `ACCEPTED` (pre-queue) | `QUEUED` | spec pronta | `attempt.json` scritto | **spec prima di `state`** |
| T3 | `QUEUED` | `ACCEPTED` (launch) | scheduler sceglie il job | `selectDispatch`: RAM libera e slot | `state` |
| T4 | `QUEUED` | `CANCELLED` | `POST /cancel` | — | `state` |
| T5 | `ACCEPTED` (launch) | `RUNNING` | `identity` presente, pid vivo | riconciliazione | `state`, poi log |
| T6 | `ACCEPTED` (launch) | `START_FAIL` | `launchWrapper` fallisce o scade a 5 s | — | `state` |
| T7 | `ACCEPTED` / `RUNNING` | `TERMINATED` | `exitcode` valido | riconciliazione | `state` |
| T8 | `ACCEPTED` / `RUNNING` | `NOT_CONFIRMED` | `identity` presente, processo non verificabile, nessun `exitcode` | riconciliazione | `state` |
| T9 | `ACCEPTED` (launch) senza `identity` né `exitcode` | `START_FAIL` | riconciliazione: lancio non confermato | — | **`cancel_requested` prima di `state`** |
| T10 | `START_FAIL` con `identity` e senza `exitcode` | `START_FAIL` (stato invariato) | un wrapper in ritardo compare | — | `cancel_requested`; il job viene fermato |
| T11 | `RUNNING` | `RUNNING` + `cancel_requested` | `POST /cancel` | stato `ACCEPTED` o `RUNNING` | marcatore; lo stato cambia solo con `exitcode` |
| T12 | qualsiasi | `CORRUPT` | file del wrapper non valido | riconciliazione | `state` |

Esito di T11: il job termina con `exitcode` di motivo `KILLED_BY_REQUEST`, quindi `RUNNING` → `TERMINATED`.
Un `cancel` su un job in esecuzione **non** produce `CANCELLED`: lo stato `CANCELLED` esiste solo per la coda.

### 3.1 Ordine di scrittura: perché conta

- **Spec prima di `QUEUED`** (T2): un `QUEUED` deve sempre avere la sua spec, altrimenti lo scheduler non sa cosa lanciare.
- **Marcatore di cancel prima di `START_FAIL`** (T9): se il lancio arrivasse in ritardo, il job deve essere fermato.
  Scrivere prima `START_FAIL` e poi il marcatore lascerebbe un job vivo con stato "fallito".
- **Log dopo `state`, con `logged_state`** (riconciliazione del log): dopo un crash, al riavvio `logged_state` viene
  confrontato con `state` e l'evento viene riscritto se differiscono. Il caso `state` già scritto ma evento mancante è coperto.

---

## 4. Invarianti [P]

Queste proprietà devono valere sempre. Ciascuna dovrebbe avere un test che fallisce se viene violata.

- **I1 Slot.** Solo `ACCEPTED`, `RUNNING` e `NOT_CONFIRMED` occupano uno slot e la loro RAM stimata.
- **I2 At-most-once.** Un `attemptId` avvia al massimo un wrapper (lock `mkdir`).
- **I3 Finalità.** `TERMINATED` e `CANCELLED` non si riscrivono mai. `START_FAIL` non passa mai a `RUNNING`.
- **I4 Nessun orfano sostituito.** Un `ORPHANED_START` non viene mai rimosso dall'agente; lo sblocco richiede l'operatore.
- **I5 Terminazione prima del retry.** Un nuovo tentativo parte solo dopo `TERMINATED` o `START_FAIL` con
  terminazione confermata. Un `NOT_CONFIRMED` non rilancia.
- **I6 Scrittura serializzata.** Ogni scrittura di stato avviene sotto `g_queueMutex`.
- **I7 Riavvio idempotente.** Eseguire due volte la riconciliazione senza cambiamenti di file non produce modifiche.
  Il test esiste: "secondo avvio senza modifiche".

---

## 5. Problemi trovati leggendo il codice

Questi punti emergono dal confronto tra design e implementazione. Sono quelli da decidere prima di scrivere il dispatcher.

**P1. `ACCEPTED` ha due significati.** Il registro scrive `ACCEPTED` come stato iniziale dell'ammissione (T1), prima che
la spec sia scritta. Lo scheduler scrive lo stesso `ACCEPTED` quando sceglie un job per il lancio (T3). Sono due fasi
diverse, con regole diverse: nella prima il tentativo non ha spec e non occupa slot per lo scheduler; nella seconda sì.
Oggi il codice le distingue per la presenza di `attempt.json`. Un crash tra la scrittura della spec e `QUEUED` lascia un
`ACCEPTED` con spec, che lo scheduler conta come lancio scelto. Il risultato è corretto solo perché la riconciliazione
lo porta a `START_FAIL` dopo.
→ Proposta: introdurre `ADMITTED` per la fase pre-queue. [P]

**P2. Il design non ha `NOT_CONFIRMED`, `START_FAIL` né `CORRUPT`.** Sono stati aggiunti in implementazione per
coprire casi reali (lancio non confermato, wrapper in ritardo, file danneggiati). Sono necessari, ma non sono ancora
nella specifica.
→ Proposta: aggiungerli alla tabella della sezione 2 del design, con la regola di terminazione di ciascuno.

**P3. Gli stati di tentativo del design non sono implementati.** Il design prevede `CLAIMED → STAGING → LAUNCHING →
RUNNING → COLLECTING → ENDED`, più `CANCELLING`. Il codice ha solo `ACCEPTED → RUNNING → TERMINATED`. `STAGING` e
`COLLECTING` dipendono dal trasferimento file, che non esiste ancora.
→ Proposta: non aggiungere `STAGING`/`COLLECTING` finché non c'è il trasferimento. `CANCELLING` non serve: il marcatore
`cancel_requested` già descrive la richiesta senza uno stato separato. [P]

**P4. Nessun mapping da `exitcode` a esito di run.** Il design definisce `SUCCEEDED`, `FAILED` e gli esiti `ENDED`
(`APP_FAILURE`, `RESOURCE_FAILURE`, `INFRA_FAILURE`). Il codice registra `TERMINATED` con codice e motivo
(`EXITED`, `KILLED_BY_REQUEST`, `SIGNALED`), ma non decide l'esito. [A]
→ Serve una tabella esplicita: per esempio `EXITED` con 0 → `SUCCEEDED`; `EXITED` con non zero → `APP_FAILURE`;
`START_FAIL` → `INFRA_FAILURE`; `KILLED_BY_REQUEST` → `CANCELLED`. Le scelte di colonna sono dell'operatore.

**P5. `CORRUPT` è finale o no?** Oggi la riconciliazione riesamina ogni tentativo che non sia `TERMINATED` a ogni ciclo.
Un `CORRUPT` non libera lo slot e non si risolve da solo. [A]
→ Proposta: `CORRUPT` non occupa slot, resta visibile in `GET /runs`, e si chiude solo con dichiarazione dell'operatore,
come `ORPHANED_START`. Da confermare.

**P6. Il design descrive una funzione di transizione pura, il codice no.** Il design (sezione 8) dice che la transizione è
`(stato, evento) → stato`. Oggi le scritture sono disperse fra handler, scheduler e monitor, e la regola è implicita in
ciascun punto. Questo rende difficile verificare che le transizioni siano complete.
→ Proposta: un modulo `Transitions` con `transition(state, event) → expected<state, error>`, usato da tutti i punti di
scrittura, e una tabella di test che copre ogni coppia stato-evento. [P]

**P7. Il dispatcher non ha ancora una macchina a stati.** Il centrale è solo un ricevitore. Gli stati `QUEUED → ACTIVE →
SUCCEEDED | FAILED | CANCELLED` e il tentativo si verificano solo sull'agente. [A] Sezione 6.

---

## 6. Macchina a stati del run sul dispatcher [D] / [A]

Il design [D] definisce, a livello di run:

- `QUEUED → ACTIVE → SUCCEEDED | FAILED | CANCELLED` (solo gli ultimi tre sono terminali).
- `UNSATISFIABLE` è un motivo di blocco su `QUEUED`, non uno stato, ricalcolato a ogni ciclo.
- `RUNNING → INFRA` solo con terminazione confermata, o con timeout di silenzio più intervento dell'operatore.
- `INFRA → QUEUED` (retry) solo con terminazione confermata e tentativi residui.
- `DECLARED_DEAD` è un evento dell'operatore, con attore e motivazione persistiti.

Mapping proposto tra run e tentativo [P]:

| Run | Tentativo sull'agente |
|---|---|
| `QUEUED` | `QUEUED` (o `ADMITTED`, se P1 viene accettata) |
| `ACTIVE` | `ACCEPTED` (launch), `RUNNING`, `NOT_CONFIRMED` |
| `SUCCEEDED` / `FAILED` | `TERMINATED` con esito da P4 |
| `CANCELLED` | `CANCELLED` in coda, o `TERMINATED` con `KILLED_BY_REQUEST` |
| `INFRA` | `START_FAIL`, `NOT_CONFIRMED` con terminazione confermata, `CORRUPT` |

Il run non ha un proprio file di stato: il suo stato è calcolato dagli stati dei suoi tentativi. Questo evita due fonti
di verità. [P]

---

## 7. Decisioni richieste

1. **P1:** introdurre `ADMITTED` per la fase pre-queue? *(Consiglio: sì, è una modifica piccola che elimina la
   sovrapposizione.)*
2. **P2:** approvare `NOT_CONFIRMED`, `START_FAIL` e `CORRUPT` come stati ufficiali, con le regole della sezione 2.
3. **P3:** rinviare `STAGING` e `COLLECTING` al milestone dei file; non introdurre `CANCELLING`. *(Consiglio: sì.)*
4. **P4:** tabella di mapping `exitcode → esito`. Chi decide i valori?
5. **P5:** `CORRUPT` si chiude solo con l'operatore? *(Consiglio: sì.)*
6. **P6:** modulo `Transitions` con tabella di test prima del dispatcher? *(Consiglio: sì.)*
7. **START_FAIL:** il TODO lo marca "da approvare nel documento di design". Questo documento lo propone; l'approvazione
   resta da dare.

---

## 8. Prossimi passi, nell'ordine

1. Approvazione delle decisioni della sezione 7.
2. Aggiornamento di `docs/Peacock-riepilogo-decisioni.md`, sezione 8, con i riferimenti a questo documento.
3. Test di tabella per le transizioni `T0`–`T12`: un test per ogni riga della tabella della sezione 3, incluse le transizioni
   proibite (per esempio `START_FAIL → RUNNING`).
4. Solo dopo: la macchina a stati del dispatcher, come specifica separata e poi come codice.
