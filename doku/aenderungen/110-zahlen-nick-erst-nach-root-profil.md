# 110 — Zahlen-Nickname erst, wenn das Root-Profil geladen ist

**Plugin 8.0.27.** Fuer Windows gebaut (MSVC, Release x64) und als Release verteilt, aber **nicht**
im TeamSpeak-Client geprueft.

**Ausloeser:** Bei schlechter Verbindung (TeamSpeak haengt, trennt und verbindet neu) bekam der Besitzer ploetzlich
einen Nickname aus Zahlen, obwohl im Root-Channel `NicknameRandomizer=False` steht.

**Begriffe:** *Root-Profil* = die Einstellungen aus der Beschreibung des Channels „Root“. Sie kommen **nach** dem
Verbinden als eigene Antwort vom Server an. *Zufallsname* = der Nickname aus 8–10 Ziffern fuer den Ingame-Channel.

## 1. Was wurde geaendert?

| Wo | Aenderung |
|---|---|
| `src/ts/nick/nick_anonymize.c` (`nick_anonymize_before_ingame`) | Eine Bedingung mehr: ohne geladenes Root-Profil (`server_profile_is_active()`) wird **nichts** umbenannt. |
| `tests/nick_anonymize_test.c` | Neuer Block [7] mit 3 Pruefungen; Stub fuer `server_profile_is_active()`. |

Nicht angefasst: Profil-Laden, Standardwerte im Profil, Wiederherstellen des Namens im Hub, Channel-Verwaltung.

## 2. Wie war es vorher?

Solange kein Root-Profil geladen ist, liefert `server_profile_get_nickname_randomizer()` den alten Standardwert
**„an“** (fuer Server ohne diesen Schluessel). Nach einem Neuverbinden passiert Folgendes:

1. Die Verbindung steht wieder; TeamSpeak setzt einen in den **letzten Channel** zurueck — den Ingame-Channel.
2. Das Plugin sieht „schon im Ingame-Channel, aber mit echtem Namen“ und ruft die Umbenennung auf.
3. Das Root-Profil ist noch nicht da → Standardwert „an“ → **Zahlen-Nickname**.
4. Erst danach kommt das Profil mit `nickRand=0` an. Zu spaet.

Im Log des Besitzers (03.12.):

```
19:35:20.625 TS-EVT: CONNECTION_ESTABLISHED conn=1
19:35:20.627 NICK: pre-ingame anonymized -> 130459461
19:35:20.964 PROFILE: applied - ... nickRand=0 ...
```

Zwischen Umbenennung und Profil liegen 340 ms; bei haengender Leitung waren es bis ueber 10 Sekunden. Derselbe Fehler
trat beim Tab-Wechsel auf (siehe [Doku 109](109-conan-tab-bleibt-aktiv-bei-mehreren-server-tabs.md)), weil auch dort
das Profil neu geladen wurde.

Beim normalen Weg (Hub → Ingame) gab es das Problem nicht: dieser Wechsel wartet schon immer auf das Profil.

## 3. Warum ist die neue Loesung besser?

- **Die Entscheidung faellt erst, wenn die Einstellung des Servers bekannt ist.** Ein Server mit
  `NicknameRandomizer=False` bekommt nie mehr Zahlen-Namen.
- **Server mit Zufallsnamen verlieren nichts.** Der Channel-Takt ruft die Funktion immer wieder auf; sobald das Profil
  da ist und „an“ sagt, wird beim naechsten Takt umbenannt.
- **Eine Zeile, eine Stelle.** Beide Aufrufer (vor dem Wechsel in den Ingame-Channel und „schon im Ingame-Channel“)
  gehen durch dieselbe Funktion.

## 4. Wie funktioniert es?

```
nick_anonymize_before_ingame():
    nicht verbunden / falscher Thread        -> nichts tun
    Root-Profil NICHT geladen                -> nichts tun   (neu)
    Profil sagt NicknameRandomizer=False     -> nichts tun
    sonst                                    -> wie bisher umbenennen
```

**Thread-Vertrag:** unveraendert, nur TS-Callback-Thread. `server_profile_is_active()` ist ein sperrfreier Lesezugriff.

**Bekannte Grenze:** Auf einem Server **mit** Zufallsnamen ist nach einem Neuverbinden der echte Name fuer den kurzen
Moment sichtbar, bis das Profil da ist. Vorher wurde in diesem Moment geraten — auf Kosten der Server, die es
ausgeschaltet haben.

## 5. Wie wurde es getestet?

**Gelaufen:**

- `.\build.ps1 -SkipDeploy` (MSVC v145, Release x64): Build OK, 0 Warnungen.
- `bash tests/run_tests.sh` mit MinGW-GCC unter Windows: `nick_anonymize_test` bestanden, darin neu Block [7]:
  Profil fehlt → echter Name bleibt; Profil sagt „aus“ → echter Name bleibt; Profil sagt „an“ → Ziffern beim naechsten
  Aufruf. (Zum Gesamtstand der Suiten siehe Doku 109, Abschnitt 5.)

**Nicht geprueft (offen):** der Ablauf im echten TeamSpeak-Client.

**Vor dem Verteilen im TeamSpeak-Client pruefen:**

1. Server mit `NicknameRandomizer=False`, im Ingame-Channel sein, Netzwerk kurz trennen (oder TeamSpeak neu verbinden
   lassen): der Name bleibt der echte; `plugin.log` zeigt **keine** Zeile `NICK: pre-ingame anonymized`.
2. Server mit `NicknameRandomizer=True`: nach dem Neuverbinden erscheint `NICK: pre-ingame anonymized` **nach**
   `PROFILE: applied`.

## 6. Lerneffekt

Ein Standardwert fuer „Einstellung fehlt“ ist nicht dasselbe wie „Einstellung noch nicht angekommen“. Wer in der
Wartezeit schon handelt, handelt nach dem Standardwert — und der kann das Gegenteil von dem sein, was der Server will.
