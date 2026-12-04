# 111 — Tab-Wechsel fragt den neuen Tab nicht mehr ab; Log-Zeile am Anfang des Ereignisses

**Plugin 8.0.28.** Fuer Windows gebaut (MSVC, Release x64) und als Release verteilt. **Die Wirkung gegen den Haenger
ist nicht bestaetigt** (siehe Abschnitt 5).

**Ausloeser:** Mit 8.0.27 ([Doku 109](109-conan-tab-bleibt-aktiv-bei-mehreren-server-tabs.md)) fror beim Besitzer der
ganze TeamSpeak-Client ein, sobald er im Ingame-Channel „in neuem Tab verbinden“ waehlte.

**Begriffe:** *Haupt-Thread* = der eine Thread von TeamSpeak, auf dem die Oberflaeche und alle Plugin-Ereignisse
laufen. Steht er, steht das ganze Programm. *Tab-Ereignis* = `ts3plugin_currentServerConnectionChanged`; TeamSpeak ruft
es auf, wenn ein anderer Server-Tab sichtbar wird — auch fuer einen Tab, der gerade erst angelegt wird.

## 1. Was wurde geaendert?

| Wo | Aenderung |
|---|---|
| `src/ts/adapter/ts3_adapter.c/.h` (`ts3_keep_active_connection`) | Die Entscheidung „bei der aktiven Verbindung bleiben?“ fragt nur noch die **aktive** Verbindung ab. Der Aufruf `ts3_connection_has_root_channel()` fuer die **andere** Verbindung entfaellt. |
| `src/ts/entry/ts3_entry.c` (Tab-Ereignis) | Neue Log-Zeile **vor** jeder Entscheidung: `TS-EVT: tab event conn=N (active conn=M, profile=0/1)`. |

Nicht angefasst: der Rest von 109 und 110, Audio-Pfad, Channel-Verwaltung.

## 2. Wie war es vorher?

Im Tab-Ereignis lief (wenn das Root-Profil noch nicht geladen war) eine Abfrage der Channel-Liste des **neuen** Tabs.
Dieser Tab wird in dem Moment von TeamSpeak erst aufgebaut. Eine Abfrage an eine halb fertige Verbindung, mitten aus
dem Ereignis heraus, ist der einzige neue TeamSpeak-Aufruf aus 109, der an dieser Stelle blockieren kann.

Was die Logs des Besitzers (04.12., 19:56:17) zeigen:

- TeamSpeak-Log: ab da alle 5 s `callbackWaits2 wait exceeded 5 secs` fuer Aufnahme- und Wiedergabegeraet — die
  Audio-Threads warten auf etwas, das der Haupt-Thread haelt. Ein zweiter Tab wird nicht mehr angelegt.
- `plugin.log`: **keine** Zeile vom Plugin in diesem Moment, auch nicht `tab switch ... ignored`. Zwei Sekunden spaeter
  meldet nur der Wakeup-Thread `no echo for own-client CEDRAIN` — der Haupt-Thread antwortet nicht mehr.
- Mit 8.0.26 gab es am Vortag bei denselben Schritten keine `callbackWaits2`-Zeilen.

**Ehrlich:** Laut Log war das Root-Profil geladen; dann laeuft die entfernte Abfrage gar nicht. Die Aenderung entfernt
also die einzige erkennbare Gefahrenstelle, **erklaert den Haenger aber nicht sicher.**

## 3. Warum ist die neue Loesung besser?

- **Kein TeamSpeak-Aufruf mehr an eine Verbindung im Aufbau** aus dem Tab-Ereignis heraus.
- **Der naechste Haenger ist lesbar.** Steht `TS-EVT: tab event ...` als letzte Zeile im Log, haengt es im Plugin nach
  dieser Zeile. Fehlt sie, wurde das Plugin gar nicht erreicht und die Ursache liegt davor.
- **Einfachere Regel.** Bleiben = aktive Verbindung lebt UND (Root-Profil geladen ODER aktive Verbindung hat einen
  Root-Channel).

Preis: Ist der aktive Tab ein fremder Server, der zufaellig einen Channel „Root“ hat, bleibt das Plugin dort, auch
wenn man einen Conan-Tab oeffnet. Abhilfe: den fremden Tab trennen.

## 4. Wie funktioniert es?

```
Tab-Ereignis(neuer Tab):
    Log: "TS-EVT: tab event conn=N (active conn=M, profile=P)"        <- neu, immer zuerst
    bleiben?  =  aktive Verbindung verbunden
                 UND ( Root-Profil geladen ODER aktive Verbindung hat Root-Channel )
    bleiben  -> Log "tab switch ... ignored", sonst nichts
    sonst    -> wie frueher: zuruecksetzen und dem sichtbaren Tab folgen
```

**Thread-Vertrag:** unveraendert, nur TS-Callback-Thread.

## 5. Wie wurde es getestet?

**Gelaufen:**

- `.\build.ps1 -SkipDeploy` (MSVC v145, Release x64): Build OK, 0 Warnungen.
- `bash tests/run_tests.sh` (MinGW-GCC unter Windows): 33 Suiten + `layering_guard` bestanden; die drei nur unter
  Linux uebersetzbaren Suiten wie in Doku 109.

**Nicht geprueft (offen):**

- **Ob der Haenger weg ist.** Der Ablauf wurde nicht im TeamSpeak-Client nachgestellt; es gibt keinen Unit-Test dafuer.

**Wenn es wieder haengt:**

1. `plugin.log` sichern (letzte Zeilen).
2. Vor dem Beenden ein Abbild erstellen: Task-Manager → Details → Rechtsklick `ts3client_win64.exe` →
   „Speicherabbilddatei erstellen“. Die Debug-Symbole der Builds 8.0.27 und 8.0.28 liegen beim Entwickler; mit dem
   Abbild ist die genaue Stelle sichtbar.

## 6. Lerneffekt

In einem Ereignis, das TeamSpeak **waehrend** eines eigenen Umbaus ausloest (Tab wird angelegt), fasst man nur an, was
schon fertig ist. Und: die erste Zeile eines heiklen Ereignisses gehoert ins Log, bevor irgendetwas entschieden wird —
sonst sieht ein Haenger im Plugin genauso aus wie einer davor.
