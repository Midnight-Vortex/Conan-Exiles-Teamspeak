# 112 — Okklusion für große Gruppen (100+ Spieler), Plugin 8.0.29

**Stand:** 2026-12-12. Nur das Plugin ist geändert; Mod und Protokoll bleiben gleich.
Im echten Spiel noch **nicht getestet** (siehe Abschnitt 5).

## 1. Was war das Problem?

Die Mod prüft mit Strahlen („Line Traces“), ob zwischen dir und einem Sprecher eine Wand ist.
Welche Spieler sie prüfen soll, sagt ihr das Plugin in jeder Antwort mit einer Liste von höchstens
**16 Prüfpunkten**.

Bis 8.0.28 war diese Liste einfach „die 16 nächsten Spieler im Umkreis von 60 m“, jedes Mal neu
ausgerechnet. Ein Wandwert galt nur **1 Sekunde**.

Folge in einer dichten Menge (z. B. 100 Leute auf dem Marktplatz, alle in Hörweite):

- 84 Spieler kamen **nie** auf die Liste → nie ein Wandwert → klangen immer, als stünde keine Wand dazwischen.
- Ein Flüsterer 5 m entfernt belegte einen Platz, den ein Rufer in 30 m gebraucht hätte.
- Ein Rufer in 61 m oder mehr bekam nie einen Wert, obwohl man ihn hören kann.

Gemeldet hat das ein Entwickler, der den Code für eine Mumble-Version übernimmt: „Auch der 60. Spieler
muss Okklusion haben.“

## 2. Was wurde geändert?

Die Liste bleibt bei **16 Einträgen** (gleiche Antwortgröße, gleiche Strahlenzahl in der Mod).
Neu ist, **wer** auf die Liste kommt:

```
1. Wer kommt in Frage?   nur wer hörbar ist:
                         Stimmreichweite (Flüstern/Normal/Rufen, wie beim Ton begrenzt)
                         + Hörbonus + 10 m Vorlauf (höchstens 100 m)

2. Plätze 1-4            die nächsten Sprecher (spricht gerade oder hat vor < 2 s gesprochen)
                         -> jede Antwort, die Mod gibt ihnen den Fächer wie bisher

3. Plätze 5-16           wer am längsten keinen Wert mehr hatte ("am meisten überfällig"):
                           spricht gerade      soll alle 0,1 s neu
                           hat gerade geredet  soll alle 0,25 s neu
                           still               soll alle 1 s neu
                         2 Plätze sind immer für Stille reserviert (nie ausgehungert)
```

Dazu:

- **Werte halten länger:** 2 s voll gültig (statt 1 s), danach blenden sie bis 5 s langsam aus.
  Das überbrückt kurze Hänger des Spiels.
- **Wer den Server verlässt, wird vergessen:** Bekommt ein neuer Spieler dieselbe TeamSpeak-ID,
  erbt er nicht den Wandwert seines Vorgängers. Eine Mod-Antwort, die noch unterwegs war, wird für diese
  ID 0,5 s lang verworfen, damit der alte Wert nicht wieder auflebt.
- **Kleine Gruppen wie bisher:** Sind höchstens 16 Spieler in Frage, stehen alle auf der Liste,
  der Nächste zuerst — genau wie vor 8.0.29.

## 3. Warum ist das besser / stabiler?

| | bis 8.0.28 | ab 8.0.29 |
|---|---|---|
| 100 hörbare Spieler | 16 mit Wert, 84 nie | alle mit Wert |
| Alter des Werts: 100 still | 84 ohne Wert | ≤ 0,7 s |
| 8 Sprecher, 92 still | 84 ohne Wert | Sprecher ≤ 0,2 s, Stille ≤ 1,0 s |
| 25 Sprecher, 75 still | 84 ohne Wert | Sprecher ≤ 0,3 s, Stille ≤ 1,5 s |
| 50 Sprecher, 50 still | 84 ohne Wert | Sprecher ≤ 0,5 s, Stille ≤ 2,5 s (leicht ausgeblendet) |
| alle 100 reden | 84 ohne Wert | jeder ≤ 0,8 s |
| Strahlen pro vollem Takt in der Mod | bis ca. 145 (gerechnet) | unverändert |
| Antwortgröße | ≤ 640 Bytes | ≤ 640 Bytes (Test: 555 im schlimmsten Fall) |
| Flüsterer weit weg | belegt einen Platz | kommt nicht in Frage |
| Rufer über 60 m | nie geprüft | geprüft (bis 100 m) |

Die Zahlen stammen aus einer Simulation im Unit-Test (`sim_crowd`): Das Plugin baut alle 100 ms eine
Liste, die „Mod“ liefert 100 ms später die Werte genau für diese Spieler (die Mod prüft die ganze Liste
in jedem zweiten 20-Hz-Takt, 074). Gemessen wird jeweils kurz bevor neue Werte ankommen, also im
ungünstigsten Moment.

Bei sehr vielen Sprechern gleichzeitig reicht die Zahl der Plätze nicht für alle Wunschzeiten. Dann gehen
**Sprecher vor** (die hört man ja), und Stille werden seltener geprüft. Ihr Wert kann dann über 2 s alt
werden und wird leicht ausgeblendet. Das ist unkritisch: Wer still ist, ist nicht zu hören. Fängt er an zu
reden, ist er sofort der Dringendste und kommt in der nächsten Runde dran.

## 4. Wie funktioniert es? (für Einsteiger)

- Das Plugin merkt sich nicht „wen habe ich zuletzt gefragt“, sondern schaut bei jeder Antwort nur,
  **wie alt** der letzte Wandwert jedes Spielers ist. Wer am meisten überfällig ist, kommt dran.
  Wenn die Mod einmal einen Eintrag auslässt, wird der Wert einfach älter und der Spieler kommt
  von selbst wieder dran — es kann nichts „hängen bleiben“.
- Ob jemand spricht, weiß das Plugin aus TeamSpeak (Sprechstatus) und daraus, ob seine Stimme gerade
  abgespielt wurde (wie bei den Mundbewegungen, 098).
- Die Hörweite rechnet das Plugin mit **derselben Formel** wie der Ton (`audio_remote_hear_range`).
  Der Ton-Teil meldet dazu seine Grenzen (Stimm-Obergrenze und Hörbonus) an die Auswahl.
- Ein Spieler, der noch nie geprüft wurde, zählt als „5 s alt“ und ist damit sofort dran.

Geänderte Dateien:

| Datei | Änderung |
|---|---|
| `src/core/proximity/occlusion.h/.c` | neue Auswahl in `occlusion_format_probes` (+ `nowMs`), Ausblenden 2–5 s in `occlusion_get`/`occlusion_get_info`, neu `occlusion_set_hear_params`, `occlusion_forget_client` |
| `src/core/proximity/talk_state.h/.c` | neu `talk_state_voice_age_ms` (wie lange ist die letzte Stimme her) |
| `src/ts/proximity/ts3_proximity_audio.c` | meldet die Hörgrenzen pro Durchlauf; vergisst Okklusion beim Verlassen/Verdrängen eines Clients |
| `src/core/http/pos_http_server.c` | übergibt die Uhrzeit an die Auswahl |
| `tests/occlusion_test.c`, `tests/run_tests.sh`, `tests/http_takeover_itest.c` | neue Tests, Verknüpfung mit `talk_state.c`, Stub-Signatur |
| `src/ts/entry/ts3_entry.c` | Version 8.0.29 |

## 5. Tests und offene Punkte

Durchgeführt (Host-Tests, MSYS2-gcc):

- `occlusion_test`: Hörweiten-Filter (Flüsterer drin/draußen, Rufer 70 m, Begrenzung auf die Hub-Obergrenze),
  Sprecher zuerst, „hat gerade geredet“ bleibt vorne, 2 Plätze für Stille auch bei 25 Sprechern, kaputte
  Stimmreichweite (NaN), 16 Einträge im schlimmsten Fall passen in 640 Bytes (555), Ausblenden 2–5 s,
  Überlauf des 32-Bit-Zählers, Vergessen eines Clients samt verspäteter Mod-Antwort, fünf Massen-Simulationen
  (Werte oben). **Bestanden.**
- Unabhängige Durchsicht (Review-Agent): Thread-Regeln, 32/64-Bit-Rechnung und Puffergrenzen in Ordnung.
  Umgesetzt wurden daraus: Sperre gegen verspätete Mod-Antworten nach dem Vergessen, ehrlichere Simulation
  (Messung vor dem Eintreffen, mehr Sprecher-Mischungen), Zurücksetzen der Hörgrenzen beim Abschalten,
  kein „hat gerade geredet“ mehr nach 24,8 Tagen Laufzeit, aktualisierte Thread-Kommentare.
- Alle anderen Suiten wie vorher; `player_table_test`, `render_state_test`, `proto_flush_test` lassen sich
  unter MSYS2 nicht übersetzen — **auch ohne diese Änderung** (Linux-only-Funktionen / SDK-Typen).

**Offen — nur im Spiel prüfbar:** Die Mod muss jedes Ergebnis der richtigen Client-ID zuordnen, auch wenn
sich die Liste zwischen zwei Antworten ändert. Laut Doku (061) liest sie die Liste dynamisch ein und
schreibt `cid:pct` selbst — das passt. Geprüft im Blueprint ist es nicht. Test: Server mit `EnableOcclusion=True`,
`plugin.cfg` → `OcclusionDebug=1`, mehr als 16 Spieler in Hörweite, und im `OCC-DBG`-Log nachsehen, ob
Spieler hinter einer Wand gedämpft und freie Spieler frei sind.

## 6. Fragen aus der Mumble-Portierung (zur Einordnung, nicht umgesetzt)

- **Mehrere Wände / Wanddicke:** Die Mod misst heute nur für die 4 nächsten Sprecher eine „Dicke“ (ein Strahl
  hin, einer vom Sprecher zurück). Bei 3 Wänden ist das die ganze Strecke inklusive Luft dazwischen; Wände
  zählen kann sie nicht. Eine Liste „Wand 1, Luft, Wand 2, …“ wäre möglich (schrittweise Strahlen von beiden
  Seiten), braucht aber Mod- **und** Protokolländerung (v3-Eintrag). Eigenes Paket, Entscheidung beim Owner.
- **Strahlenzahl (Korrektur 2026-12-12):** Die früher genannten „≤ 57 Strahlen pro Takt“ stammen aus 071 (vor v2).
  Aus dem Asset gezählt: eigener Raum 9, je Fächer-Sprecher bis 6 + 9 (Raum) + 16 (Umweg), übrige Sprecher je 1,
  dazu 3 → mit 4 Fächern grob 9 + 4 × 31 + 12 ≈ 145 im schlimmsten Fall. Gerechnet, nicht gemessen; 8.0.29 ändert
  daran nichts. Gemessen ist nur der Editor-Test (PIE, mit Python-Aufwand): 5–14 µs pro Strahl, 0,40 ms pro Takt
  mit 6 Sprechern (061, 074) — im echten Spiel noch nicht.
- **Mod sendet das Ergebnis wiederholt:** `OccString` wird von jedem Positions-POST mitgeschickt, bis der nächste
  Okklusions-Takt es ersetzt. Das Plugin setzt bei jedem Speichern die Zeit neu; das „Alter“ eines Werts ist also
  die Zeit seit dem letzten POST, der ihn enthielt (bis ca. 100 ms zu optimistisch). Die Rotation funktioniert
  trotzdem: Wer nicht mehr auf der Liste steht, fällt beim nächsten Takt aus `OccString` heraus. Offen: ob der
  schnelle Zwischentakt (nur die nächsten `OccFast`) `OccString` kürzt.
- **Zuordnung:** Laut Asset nimmt die Mod die Client-ID aus demselben Listeneintrag, den sie gerade prüft, und gibt die
  Fächer nach Listenposition (keine eigene Sortierung). Die neue Reihenfolge (Sprecher zuerst) passt also; im Spiel
  noch bestätigen.
- **OccBudget:** Legt fest, wie viele Sprecher den teuren Fächer (bis ~31 Strahlen mit Raum und Umweg) bekommen
  und wer nur einen Strahl. Bei wenigen Spielern greift es nie; in Mengen begrenzt es die Kosten pro Takt. Der Rest
  wird nicht „verschoben“ (so stand es im Plan 072), sondern bekommt je einen Strahl. **Wichtig:** Die Mod rechnet
  `OccBudget` 15..60 in 1..4 Fächer um; Werte über 60 bringen nichts (auch 200 = 4 Fächer). Sinnvoller Vergleich: 20 gegen 60.
- **Asynchrone Strahlen (mehrere Kerne):** Im normalen Engine-Blueprint gibt es keinen Knoten dafür (UE 5.8.2, nur C++).
  Funcom liefert im eigenen Plugin „Dreamworld“ einen Knoten `AsyncLineTraceByChannel` mit, auch im fertigen Spiel —
  aber als veraltet markiert („Conan Exiles doesn't use the async scene“), Rückgabe-Pins unbekannt, ungetestet.
  Nur als Versuch in einer DevKit-Kopie sinnvoll, und erst wenn eine Messung zeigt, dass die Strahlen wirklich stören.
- **Async-Test im DevKit (2026-12-12, PIE, Karte AlmostEmpty, nichts gespeichert):**
  - `AsyncLineTraceByChannelProxy` ist eine Unterklasse von `BlueprintAsyncActionBase`. Im Blueprint wird daraus ein
    Async-Knoten mit dem Ausgang **On Completion** und den Werten **Out Hit** (volles HitResult) und **Was Hit**.
    Python zeigt die Fabrik-Funktion nicht an (typisch für Async-Knoten); aufrufbar ist sie trotzdem.
  - Er **funktioniert**: 200 und danach 1000 Aufrufe → alle Ergebnisse kamen **im nächsten Frame** an, jeder mit Treffer.
    Auch Treffpunkt und Actor sind gleich wie beim normalen `LineTraceSingle` (Landschaft, z = 256 cm). Ein
    `Activate`-Aufruf ist nicht nötig; der Strahl startet beim Aufruf. Kanal im Test: `ECC_Camera`.
  - Nicht gemessen: wie viel Game-Thread-Zeit er wirklich spart. Die Python-Zeiten (37–54 µs pro Async-Aufruf gegen
    8,5 µs pro normalem Strahl) messen vor allem den Python-Aufwand. Jeder Aufruf legt außerdem ein eigenes Objekt
    an, also bei ~145 Strahlen pro Takt einige tausend Objekte pro Sekunde für die Speicherbereinigung.
  - **Im Blueprint-Menü fehlt er:** Die Knotensuche (Rechtsklick-Menü, geprüft mit ConanMCP 2.2.2-intern.9
    `list_available_nodes`/`find_blueprint_node` im Streamer-Blueprint) findet zu „async trace“ nur die Cast-Knoten,
    nicht den Trace selbst — veraltete Knoten blendet der Editor aus. Einbauen ginge nur über Umwege (Knoten als Text
    einfügen oder per Skript setzen), ungetestet; und Funcom kann einen veralteten Knoten jederzeit entfernen.
  - Nicht geprüft: ob er im echten Spiel (gekochte Mod) genauso arbeitet.
