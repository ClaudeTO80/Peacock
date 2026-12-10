# Peacock

Dispatcher centrale per l'esecuzione di run su più macchine di lavoro, scritto in C++23.

**Versione:** 0.1.0 (prototipo iniziale)

## Stato attuale

Il progetto è nella prima fase. Il dispatcher e l'agente non sono ancora implementati.
Questa versione contiene solo il primo componente del design:

- `peacock::EventLog` — log di eventi persistente, append-only, con numeri di sequenza
  `seq` e acknowledgement. Un evento viene rimosso dal file solo dopo l'ack del
  dispatcher, così un evento non si perde dopo un crash o una caduta di rete.

Il design completo è in `docs/Peacock-riepilogo-decisioni.md`.

## Dipendenze

- Compilatore con supporto C++23 e `std::expected` (verificato con GCC 13.3).
- CMake ≥ 3.23.
- Ninja (consigliato).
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

## Verifiche eseguite

| Configurazione | Risultato |
|---|---|
| GCC 13.3, Debug, `-Werror`, Ninja | build OK, 0 warning; `event_log`: 37 controlli, 0 falliti |
| GCC 13.3, Debug, AddressSanitizer + UndefinedBehaviorSanitizer | 37 controlli, 0 falliti, nessun report |

Non verificato: Clang, Windows, macOS, installazione del pacchetto (`find_package`) —
le regole di installazione non sono ancora scritte.

## Struttura

```
include/Peacock/EventLog.hpp   interfaccia pubblica
src/EventLog.cpp               implementazione
tests/event_log_test.cpp       test unitari (harness minimale, senza dipendenze)
3rdParty/tk4cpp                submodule TK4CPP (sola lettura, non modificare)
```

## Licenza

Vedi `LICENSE`.
