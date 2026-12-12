# Peacock: formato dei file del wrapper

Stato: **approvato** il 2026-12-11 come formato dei file. Implementati la lettura e la
ricostruzione (`AttemptRecovery`) e il wrapper che scrive `identity`, `exitcode` e rispetta
`cancel_requested` (`src/wrapper/main.cpp`, con `TK4CPP::Process`). Il wrapper usa `identity()` e
`killed_by_request` del modulo Process; `resource_usage()` non è ancora scritto su file.
Il lancio è avviato dall'agente con `TK4CPP::Process::start_detached`.

File aggiuntivi, di sola diagnostica o di output, non letti dalla ricostruzione: `stdout.log` e
`stderr.log` (output del job), `wrapper.log` (stderr del wrapper, scritto dall'agente).
Un lancio fallito non scrive né `identity` né `exitcode`: l'agente lo chiude con lo stato
`START_FAIL` nel file `state`. Un `START_FAIL` resta tale finché non compare `exitcode`. Se il wrapper
scrive `identity` dopo il fallimento, la ricostruzione scrive `cancel_requested` e lascia lo stato
`START_FAIL`: il job viene fermato e non è mai riportato `RUNNING`.

Prima del lancio il tentativo è in coda: il file `attempt.json` (comando, argomenti, `workdir`, `ramMb`,
`priority`, `submittedAtMs`) è scritto con scrittura atomica e poi lo stato diventa `QUEUED`. Il
lancio passa a `ACCEPTED` e il wrapper scrive `identity`. Un `cancel` su `QUEUED` porta a `CANCELLED`
senza creare alcun file del wrapper. Un tentativo `ACCEPTED` senza `identity` né `exitcode` è un lancio
non confermato, cioè l'agente si è fermato prima che il wrapper scrivesse `identity`. Alla riconciliazione
riceve `cancel_requested` e diventa `START_FAIL`, prima che lo stato venga scritto: così un wrapper che
parte in ritardo trova il marcatore e termina il job.

Riferimenti: `docs/Peacock-riepilogo-decisioni.md`, sezioni 2 (wrapper distaccato),
6 (liveness, terminazione confermata) e 3 (stato e comunicazione).

## 1. Scopo

Il wrapper è un processo distaccato che possiede il processo del run. Scrive su
disco lo stato necessario per ricostruire il tentativo dopo un riavvio o una
caduta dell'agente. L'agente ricostruisce lo stato dai file del wrapper, non dalla
propria memoria.

## 2. Cartella del tentativo

Ogni tentativo ha una cartella `<runs-dir>/<attemptId>/`, la stessa creata dal
lock di `RunRegistry` (vedi `include/Peacock/RunRegistry.hpp`). Il wrapper scrive
qui i file seguenti. Nessun altro processo scrive in questa cartella, salvo lo
stato `state` di `RunRegistry`.

| File | Quando viene scritto | Contenuto |
|---|---|---|
| `state` | Dall'agente, alla creazione | Stato del tentativo (es. `ACCEPTED`). Già implementato. |
| `identity` | Subito dopo l'avvio del processo, una volta sola | Identità del processo: pid e starttime (vedi sezione 3). |
| `cancel_requested` | Quando arriva un `cancel`, quando un lancio scade, o alla riconciliazione di un lancio non confermato o di un `START_FAIL` con job vivo | Marcatore vuoto. Il wrapper lo controlla e termina il processo. |
| `exitcode` | Quando il processo termina | Codice di uscita, scritto per ultimo. |

## 3. Formato di `identity`

Una riga di testo, campi separati da spazio, con versione in testa:

```
v1 <pid> <starttime>
```

- `pid`: identificatore del processo, intero positivo.
- `starttime`: istante di avvio del processo nel formato del sistema (su Linux il
  campo 22 di `/proc/<pid>/stat`, in tick). Serve a distinguere un pid riciclato
  da un processo ancora vivo, come richiesto dalla sezione 6 del documento di
  design.

La versione `v1` permette di cambiare il formato senza ambiguità. Un file con
versione sconosciuta è trattato come non leggibile, mai come identità valida.

## 4. Formato di `exitcode`

Una riga di testo:

```
v1 <exitcode> <reason>
```

- `exitcode`: intero, il codice di uscita del processo.
- `reason`: una parola tra `EXITED`, `KILLED_BY_REQUEST`, `SIGNALED`.
  `KILLED_BY_REQUEST` corrisponde a `killed_by_request` delle estensioni P0.

### Scrittura atomica obbligatoria

`exitcode` è l'ultimo file scritto. La scrittura avviene su un file temporaneo
nella stessa cartella, seguita da rinomina. Così un lettore vede o il file
completo o nessun file. Questo rende `exitcode` il segnale affidabile di
terminazione confermata, primo criterio della sezione 6.

## 5. Ordine delle operazioni

1. Il wrapper scrive `identity` con il pid e lo starttime del processo appena
   avviato.
2. Il processo gira. Il wrapper controlla periodicamente `cancel_requested`.
3. Alla terminazione, il wrapper scrive `exitcode` in modo atomico.

Se il wrapper cade tra 1 e 3, `identity` esiste e `exitcode` no. In quel caso la
terminazione si conferma con il secondo criterio della sezione 6: la macchina è
raggiungibile e il processo con quella identità non esiste più.

## 6. Ricostruzione dopo riavvio dell'agente

Per ogni cartella di tentativo, l'agente decide in questo ordine:

1. C'è `exitcode` valido: il tentativo è terminato. Lo stato si aggiorna di
   conseguenza e l'esito è registrato.
2. C'è `identity` valida e il processo con quel pid e starttime esiste: il
   tentativo è in corso. Si torna a monitorarlo.
3. C'è `identity` valida e il processo non esiste più: terminazione *non*
   confermata dal wrapper. Il tentativo resta non confermato finché il centrale
   non decide (secondo criterio della sezione 6).
4. Non c'è `identity`: il wrapper non è mai partito. Il lock senza stato segue la
   politica di `RunRegistry` (`InProgress` o `OrphanedStart`).

Un file con formato sconosciuto o corrotto non è mai trattato come identità
valida. Il caso va segnalato, non indovinato.

## 7. Questioni aperte

- Il valore `starttime` è specifico di Linux. Per Windows va definita la
  primitiva equivalente (creazione del processo e suo tempo di avvio tramite
  Job Object), come prevede il prototipo Windows indicato nelle prossime tappe
  del documento di design.
- Il polling di `cancel_requested` ha un intervallo che incide sulla latenza di
  annullamento. Il valore va misurato, non scelto a priori.
- Il formato è pensato per pochi file piccoli. Non va usato per log di output del
  processo, che restano su file separati.
