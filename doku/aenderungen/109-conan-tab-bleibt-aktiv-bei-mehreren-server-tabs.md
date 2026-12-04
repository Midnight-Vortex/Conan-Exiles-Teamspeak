# 109 — Das Plugin bleibt beim Conan-Tab, auch wenn man auf einen anderen Server-Tab schaut

**Plugin 8.0.27.** Fuer Windows gebaut (MSVC, Release x64) und als Release verteilt, aber **nicht**
im TeamSpeak-Client geprueft.

**Ausloeser:** Der Besitzer hat in TeamSpeak einen zweiten Server-Tab geoeffnet und hoerte danach **alle** Spieler im
Ingame-Channel — ohne Entfernung, ohne Stummschaltung. Das darf nie passieren.

**Begriffe:** *Tab* = eine Serververbindung im TeamSpeak-Client (man kann mehrere gleichzeitig offen haben).
*Aktive Verbindung* = die eine Verbindung, um die sich das Plugin kuemmert. *Root-Profil* = die Einstellungen aus der
Beschreibung des Channels „Root“; sie sind der Beweis, dass ein Server ein Conan-Sprachserver ist.

## 1. Was wurde geaendert?

| Wo | Aenderung |
|---|---|
| `src/ts/adapter/ts3_adapter.c/.h` | Neu `ts3_connection_has_root_channel()`: hat eine **beliebige** Verbindung einen Channel namens „Root“? Neu `ts3_keep_active_connection()`: die Entscheidung „bei der aktiven Verbindung bleiben?“. `ts3_on_connect_status_changed()` bekommt einen dritten Parameter (Root-Profil geladen?) und benutzt die Entscheidung. |
| `src/ts/entry/ts3_entry.c` | `ts3plugin_currentServerConnectionChanged` (Tab-Wechsel) fragt zuerst `ts3_keep_active_connection()`; bei „bleiben“ passiert **nichts** (kein Reset, kein Wechsel), nur eine Log-Zeile. |

Nicht angefasst: Audio-Pfad, CEPOS, Channel-Verwaltung, UI.

## 2. Wie war es vorher?

Das Plugin folgte immer dem **sichtbaren** Tab. Ein Klick auf einen anderen Server-Tab hiess:

1. alle Daten der Conan-Verbindung wegwerfen (Spielerliste, Lautstaerken, Profil),
2. Audio auf „durchreichen“ stellen,
3. die neue Verbindung uebernehmen.

Der Conan-Tab lief aber weiter, und man sass dort noch im Ingame-Channel. Weil das Plugin diese Verbindung nicht mehr
bearbeitete, kam der Ton aller Spieler dort **ungefiltert** an. Im Log des Besitzers (03.12., 20:46–20:50) sieht man
das Hin- und Herspringen: `active server tab changed -> conn=2`, `-> conn=1`, `-> conn=4` …

## 3. Warum ist die neue Loesung besser?

- **Kein Mithoeren mehr durch einen zweiten Tab.** Solange die Conan-Verbindung lebt, bleibt sie die aktive
  Verbindung. Entfernung, Stummschaltung und Filter laufen weiter, egal welchen Tab man ansieht.
- **Kein Zuruecksetzen bei jedem Klick.** Frueher wurde bei jedem Tab-Wechsel alles neu aufgebaut (Profil neu laden,
  Spielerliste leer). Das entfaellt.
- **Der Conan-Tab wird auch im Hintergrund wiedergefunden.** Bricht die Conan-Verbindung ab und verbindet sich neu,
  waehrend man einen anderen Server ansieht, uebernimmt das Plugin sie trotzdem.

## 4. Wie funktioniert es?

Eine Frage, an zwei Stellen gestellt (Tab-Wechsel und „anderer Tab ist fertig verbunden“):

```
bleiben?  =  aktive Verbindung ist verbunden
             UND (  Root-Profil ist geladen
                  ODER ( aktive Verbindung hat einen Root-Channel
                         UND die andere Verbindung hat keinen ) )
```

Der zweite Teil deckt die ersten Augenblicke nach dem Verbinden ab, in denen das Root-Profil noch unterwegs ist.

| Situation | Ergebnis |
|---|---|
| Conan-Tab aktiv, Klick auf anderen Server-Tab | bleiben (Log: `tab switch to conn=N ignored - Conan tab conn=M stays active`) |
| Conan-Tab aktiv, anderer Tab verbindet sich | bleiben |
| Aktiver Tab ist **kein** Conan-Server, Klick auf anderen Tab | wie frueher: dem sichtbaren Tab folgen |
| Aktiver Tab ist kein Conan-Server, im Hintergrund verbindet sich ein Server **mit** Root-Channel | uebernehmen (neu) |
| Conan-Tab wird getrennt | wie frueher: Plugin ruht, die naechste Verbindung wird uebernommen |

**Thread-Vertrag:** Beide neuen Funktionen laufen nur auf dem TS-Callback-Thread (dort kommen beide Ereignisse an) und
rufen die TS-API nur dort auf. Der Audio-Thread ist nicht betroffen.

**Bekannte Grenzen:**

- **Zwei Tabs auf demselben Conan-Server** (zweite Identitaet): das Plugin bearbeitet nur den Tab, der zuerst da war.
  Der zweite Tab laeuft ohne Filter. Ein Plugin auf dem eigenen PC kann das grundsaetzlich nicht verhindern — wer ohne
  Plugin in den Ingame-Channel kommt, hoert alle. Der Schutz dagegen ist das **Channel-Passwort aus der Mod** (Doku 077).
- **Plugin wird neu geladen, waehrend mehrere Tabs offen sind:** es uebernimmt zuerst den sichtbaren Tab. Ist das nicht
  der Conan-Tab, einmal den Conan-Tab anklicken.

## 5. Wie wurde es getestet?

**Gelaufen:**

- `.\build.ps1 -SkipDeploy` (MSVC v145, Release x64, `/W4 /WX`): Build OK, 0 Warnungen.
- `bash tests/run_tests.sh` mit MinGW-GCC unter Windows: 33 Suiten + `layering_guard` bestanden (u. a.
  `adapter_lifecycle_test`, `channel_manage_test`, `server_profile_test`, `nick_anonymize_test`). Drei Suiten
  (`player_table_test`, `render_state_test`, `proto_flush_test`) uebersetzen unter Windows-GCC nicht — sie sind fuer
  Linux geschrieben (`pthread_timedjoin_np`, `strcpy_s`, SDK-Typen) und haben mit dieser Aenderung nichts zu tun.

**Nicht geprueft (offen):**

- Der Ablauf im echten TeamSpeak-Client. Fuer die neue Entscheidung gibt es **keinen** eigenen Unit-Test (sie haengt an
  der TS-API mehrerer Verbindungen).

**Vor dem Verteilen im TeamSpeak-Client pruefen:**

1. Mit dem Conan-Server verbinden, ins Spiel, im Ingame-Channel sein. Zweiten Tab zu einem anderen Server oeffnen:
   man hoert im Ingame-Channel weiter nur Spieler in Reichweite; `plugin.log` zeigt die Zeile `... ignored - Conan tab
   ... stays active` und **kein** `AUDIO: mode 2 -> 0 (passthrough)`.
2. Zwischen den Tabs hin- und herklicken: kein `PROFILE: applied` bei jedem Klick.
3. Auf dem anderen Tab bleiben, Conan-Tab trennen und neu verbinden: `CONNECTION_ESTABLISHED conn=...` wird
   uebernommen, Proximity laeuft wieder.
4. Nur ein Tab mit einem Nicht-Conan-Server, dann zweiter Tab zum Conan-Server: Plugin uebernimmt den Conan-Tab.

## 6. Lerneffekt

„Der Tab, den der Nutzer ansieht“ und „die Verbindung, die das Plugin schuetzen muss“ sind zwei verschiedene Dinge.
Die alte Regel hat sie gleichgesetzt; solange man nur einen Tab hat, faellt das nicht auf.
