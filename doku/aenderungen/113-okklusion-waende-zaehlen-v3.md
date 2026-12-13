# 113 — Okklusion v3: Wände zählen, Dicke, Türen, Strahlen verteilen (Plugin 8.0.30 + Mod)

**Stand:** 2026-12-13. Plugin 8.0.30 gebaut und veröffentlicht; Mod im DevKit geändert und gespeichert,
**noch nicht gekocht** (macht der Owner). Im echten Spiel noch nicht getestet.

## 1. Was war das Problem?

Die Mod meldete pro Sprecher nur „blockiert ja/nein“ (mit Fächer-Anteil, Raum, Abstand). Ob dazwischen
**eine dünne Wand, zwei Wände mit Luft oder eine dicke Burgmauer** steht, war egal — alles klang gleich.
Für die 4 nächsten Sprecher gab es zwar einen „Dicke“-Wert, der war aber die ganze Strecke vom ersten bis
zum letzten Treffer, inklusive Luft. Außerdem schickte die Mod ihr Ergebnis bei jeder Positions-Anfrage
erneut mit, und alle Strahlen eines Takts liefen im selben Frame.

## 2. Was wurde geändert?

**Mod (`Vo_PosStreamer_Actor`, nur gespeichert, nicht gekocht):**

| Teil | Änderung |
|---|---|
| neue Funktion `OccWalls(Eye, Dest, MaxWalls)` | misst auf der Mittellinie Wand für Wand (siehe Abschnitt 4) und liefert z. B. `23S/277/23S` |
| neue Funktion `OccMat(Names, PhysName)` (pure) | Buchstabe pro Wand: `D` Tür/Tor (Name enthält „door“/„gate“), `L` Landschaft, `W` Holz, `M` Metall, sonst `S` Stein |
| `UpdateOcclusion` | ruft `OccWalls` für die Fächer-Sprecher auf, wenn etwas blockiert (`MaxWalls` = `occcfg` Wert 13, ohne neuen Plugin-Wert 0 = aus) und hängt die Liste an den v2-Eintrag: `cid:pct:art:raum:x,y,z:<wände>` |
| `UpdateOcclusion` (Verteilen) | mit `OccSplit` = 1 (`occcfg` Wert 14) kommen die `OccFast` nächsten Sprecher jeden Takt dran, die übrigen abwechselnd nach gerader/ungerader Client-ID — jeder genau einmal in zwei Takten, wie vorher, aber nur die halbe Arbeit pro Frame. Ohne neuen Plugin-Wert: altes Verhalten |
| `UpdatePosition` | nach dem Absenden wird `OccString` geleert: jedes Ergebnis geht **einmal** raus (das ` OCC=` bleibt in jeder Anfrage, sonst schickt das Plugin keine Prüfpunkte mehr) |

**Plugin 8.0.30:**

| Datei | Änderung |
|---|---|
| `occlusion.h/.c` | liest die Wandliste (v3), rechnet daraus einen Stärke-Faktor (`occlusion_wall_strength`) und speichert ihn pro Client; `occcfg` Version 3 mit zwei neuen Werten `OccWalls` (Standard 3) und `OccSplit` (Standard 1) |
| `ts3_proximity_audio.c` | Art T (durch die Wand): `Stärke × Wand-Faktor`; `OCC-DBG` zeigt `walls=` und `wallS=` |
| `hub_parser.c/.h`, `ts3_server_profile.c` | neue Root-Channel-Schlüssel `OcclusionDoorPct` (Standard 60, 0..100) und `OcclusionWallMax` (Standard 250, 100..400); `OccWalls`/`OccSplit` laufen über die vorhandene Tabelle |
| `occlusion_params.c` | `OccWalls` 0..4, `OccSplit` 0..1 |
| Tests | Wandkurve, Bit-Gleichheit, kaputte Listen, Tür bei 0 %, Root-Schlüssel, Anfragegröße |

## 3. Warum ist das besser?

- **Eine normale Wand klingt genau wie vorher** (Faktor exakt 1, im Test bitgleich zu 8.0.29).
- **Zwei Wände** klingen doppelt so stark gedämpft, **dicke Mauern** bis zu doppelt, **Türen** leichter (60 %
  einer Wand), mehrere Wände zusammen höchstens 2,5 Wände (≈ −30 dB bei voller Okklusion). Alles im
  Root-Channel einstellbar.
- **Gemischte Versionen gehen:** alte Plugins (seit 8.0.11) überspringen die Wandliste; alte Mods schicken
  keine; eine neue Mod mit altem Plugin misst nichts (Wert 13 fehlt → 0) und verteilt nicht (Wert 14 fehlt → aus).
- **Kein Ruckel-Risiko mehr durch einen vollen Takt:** die Arbeit ist auf zwei Frames verteilt.

| Fall | Faktor |
|---|---|
| eine Steinwand bis 40 cm (alle Spieler-Wände) | 1,0 |
| Holzwand | 0,8 |
| Tür / Tor | 0,6 (`OcclusionDoorPct`) |
| Wand 80 cm | 1,5 |
| Burgmauer ≥ 2 m | 2,0 |
| zwei Wände | 2,0 |
| drei Wände | 2,5 (Deckel `OcclusionWallMax`) |
| Landschaft | 1,5 × Dicke |

## 4. Wie funktioniert die Messung? (für Einsteiger)

Ein Strahl, der **in** einer Wand startet, meldet sofort einen Treffer bei 0 cm (im DevKit gemessen). Darum:

```
1. Strahl Auge -> Sprecher            -> Vorderseite Wand 1 (Material merken)
2. von dort 10, 20, 40, 80, 160 cm weiter tasten, bis der Strahl NICHT mehr "in der Wand" startet
   -> dieser Strahl zeigt auch gleich die Vorderseite der nächsten Wand
3. von dort (oder vom Sprecher) zurück zur Vorderseite -> Rückseite Wand 1 = Dicke
4. Luft = Abstand Rückseite Wand 1 -> Vorderseite Wand 2; weiter mit Wand 2 (höchstens OccWalls Wände)
   kein Ausgang innerhalb 1,6 m -> "999" (sehr dick)
```

Kosten: 4 Strahlen bei einer Wand, 7 bei zwei — nur für die (höchstens 4) Fächer-Sprecher und nur, wenn
etwas blockiert.

## 5. Tests

- **Plugin:** alle Host-Tests bestanden (neu: Wandkurve, Tür, dicke Mauer, Deckel, kaputte Listen, Tür bei 0 %,
  Root-Schlüssel, 16 Einträge im schlimmsten Fall = 1,3 KB von 4 KB). `player_table_test`, `render_state_test`,
  `proto_flush_test` lassen sich unter MSYS2 nicht übersetzen — unverändert gegenüber vorher.
- **Unabhängige Durchsicht** (Review-Agent): Funde eingebaut (Tür bei 0 % wurde als 1 gelesen, leere Lücke,
  Vorzeichen, Log-Zeile, Tests für die Schlüssel).
- **Mod im DevKit (PIE, Karte AlmostEmpty, Testwände aus echten Spieler-Bauteilen, nichts davon gespeichert),
  `UpdateOcclusion` direkt aufgerufen:**

| Aufbau | OCC-Eintrag der Mod |
|---|---|
| Wand Stufe 2 | `101:30:D:0:...:23S` |
| Wand Stufe 3 | `102:30:D:0:...:23S` |
| zwei Wände, 277 cm Luft | `103:60:D:0:...:23S/277/23S` |
| Tür | `104:30:D:0:...:19D` |
| Burgmauer | `105:60:D:0:...:999S` |
| frei | `106:0:N:0:0,0,0` (keine Liste) |

  Frame-Aufteilung mit 8 Prüfpunkten: Takt 1 `200,201,203,205,207`, Takt 2 `200,201,202,204,206`;
  ohne Aufteilung wie bisher (`200,201` / alle).
- **Offen:** Test im echten Spiel nach dem Kochen (`OcclusionDebug=1`, Zeile `OCC-DBG ... walls=2 wallS=2.00`).

### Codex-Review (2026-12-13)

- **Plugin-Code** (Diff `bfefc18..e6a9a29`): Runde 1 **APPROVED**, keine Funde.
- **Mod-Logik** (Blueprint als Text exportiert): Runde 1 REVISE mit zwei echten Fehlern in `OccWalls`, behoben und
  in PIE nachgetestet, Runde 2 **APPROVED**:
  1. Lag der Wandausgang weniger als 10 cm vor dem Kopf des Sprechers, wurde nicht gemessen und `999` gemeldet.
     Jetzt wird in diesem Fall vom Sprecher zurückgemessen (Test: `16S` statt `999S`).
  2. Mit `OccWalls = 0` (auch bei alten Plugins) lief trotzdem ein Strahl. Jetzt bricht `OccWalls` sofort ab.
- **Bewusst so gelassen:** Wände mit weniger Luft als der Tastschritt (unter ca. 10 cm) zählen als eine dicke Wand
  (akustisch praktisch dasselbe; Material der ersten Wand). Nicht geändert: Auge steckt in einer Wand (dann keine
  Liste, normale Dämpfung läuft weiter), Mittelstrahl aus `OccFan` wiederverwenden (erst nach Messung im Spiel),
  Prüfung von Spielfigur/Prüfpunkten (war vorher schon so).
- Mod danach neu gekocht (`teamspeak.pak`, 2026-12-13).

## 6. DevKit-Hinweise (für spätere Arbeiten)

- `edit_blueprint` (ConanMCP intern.9) kann den Editor weiterhin in `BlueprintEditorLibrary` abstürzen lassen
  (wie früher beim Knoten-Anlegen): einmal nach Probelauf + echtem Lauf in derselben Sitzung. Sicher war:
  **eine** Knoten-Änderung pro Editor-Start, ohne Probelauf, sofort speichern.
- Ein Funktions-Parameter namens `Target` wird von `edit_blueprint` nicht gefunden → `Dest` genannt.
- Struktur-Parameter (`HitResult`) lassen sich nicht anlegen → `OccMat` bekommt Namen als Text.
- Sicherung vor den Änderungen: `CountEmporiumDragons-Backup-20260927\teamspeak-20261212-walls-v3`.
