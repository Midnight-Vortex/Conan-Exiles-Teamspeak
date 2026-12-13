# Okklusion: alle Einstellungen im Root-Channel erklärt

**Was ist Okklusion?** Steht zwischen dir und einem Sprecher eine Wand, klingt er leiser und dumpfer, so wie
in echt. Die Mod prüft im Spiel mit „Strahlen“ (Line Traces), was dazwischen ist, und das Plugin macht daraus den
Klang. Alle Werte kommen in die Beschreibung des **Root-Channels** unter `[GLOBAL]`.

Stand: Plugin 8.0.30 und Mod vom 13.12.2026. Werte mit ★ brauchen Plugin 8.0.30 **und** die neue Mod; ältere
Versionen ignorieren sie einfach.

## Beispiel (aktuelle Server-Einstellung)

```
[GLOBAL]
EnableOcclusion=True
OcclusionIntensity=175
OcclusionAttackMs=500
OcclusionReleaseMs=250
OcclusionDiffraction=80
OcclusionReverb=85
CaveReverb=60
OcclusionDoorPct=50
OcclusionWallMax=150
OccWalls=2
OccSplit=1
OccBudget=60
OccFast=2
OccThin=80
OccFloor=70
OccSameBuilding=60
```

## 1. Ein / Aus und Stärke

### `EnableOcclusion=True`
Schaltet die Okklusion für den ganzen Server ein. **Standard: aus.** Ohne diese Zeile schickt das Plugin der Mod
keine Prüfpunkte, die Mod macht keine Strahlen, und Wände sind egal.

### `OcclusionIntensity=175`
Wie stark **eine Wand** dämpft. Standard 100, Bereich 0..300 (Prozent).

| Wert | eine Wand (volle Verdeckung) |
|---|---|
| 50 | ca. −6 dB, leicht dumpfer |
| 100 | ca. −12 dB, Höhen bis ca. 900 Hz weg |
| 175 | ca. −21 dB, deutlich dumpfer |
| 300 | ca. −36 dB, kaum noch zu hören |

0 = Wände dämpfen gar nicht (Okklusion aus, nur der Hall bleibt). Je höher der Wert, desto tiefer wird auch der
Tiefpass (nie unter 250 Hz).

### `OcclusionAttackMs=500` und `OcclusionReleaseMs=250`
Wie schnell der Klang wechselt (in Millisekunden, 0..5000):
- **Attack** = wie schnell es **dumpfer** wird, wenn jemand hinter eine Wand geht (Standard 500).
- **Release** = wie schnell es wieder **klar** wird, wenn die Wand weg ist (Standard 250).

Kleinere Werte = schneller, aber härter; größere = weicher, aber träger. 0 = sofort ohne Übergang.

## 2. Um die Ecke, Hall

### `OcclusionDiffraction=80`
Wie stark eine Stimme gedämpft wird, die **um eine Ecke oder durch eine offene Tür** kommt (die Mod findet dann
einen Umweg). Standard 100, Bereich 0..300. Bei 100: höchstens ca. −3 dB und etwas weniger Höhen; die Stimme
kommt dann aus der Richtung der Öffnung. 80 = etwas klarer, 0 = kein Unterschied zur freien Sicht.

### `OcclusionReverb=85`
Hall in **Räumen und natürlichen Höhlen ohne Zone**, abhängig davon, wie geschlossen die Mod den Raum misst.
Standard 100, Bereich 0..200. 0 = kein Raumhall.

### `CaveReverb=60`
Hall **in Zonen mit `Reverb=True`** (die vom Admin festgelegten Höhlen-Zonen). Standard 70, Bereich 0..200.
Unabhängig von `OcclusionReverb`.

## 3. Mehrere Wände, Türen ★

### `OcclusionDoorPct=50` ★
Wie viel eine **Tür / ein Tor** im Vergleich zu einer Wand dämpft. Standard 60, Bereich 0..100 (Prozent).
50 = halb so stark wie eine Wand (bei Intensität 175 etwa −10 dB). 0 = Türen dämpfen gar nicht, 100 = wie eine Wand.

### `OcclusionWallMax=150` ★
Obergrenze für **mehrere Wände** zusammen, in Prozent einer Wand. Standard 250, Bereich 100..400.

Die Mod zählt die Wände; jede normale Wand zählt 1, eine dicke Mauer bis 2, Holz 0,8, eine Tür
`OcclusionDoorPct`. Die Summe wird hier gedeckelt und mit `OcclusionIntensity` multipliziert:

| | eine Wand | zwei Wände |
|---|---|---|
| Intensität 175, WallMax 150 | ca. −21 dB | ca. −31 dB (gedeckelt auf 1,5 Wände) |
| Intensität 175, WallMax 250 | ca. −21 dB | ca. −42 dB (fast stumm) |
| Intensität 100, WallMax 250 | ca. −12 dB | ca. −24 dB |

**Tipp:** Bei hoher Intensität `OcclusionWallMax` niedrig halten (130..150), sonst sind zwei Wände praktisch stumm.

### `OccWalls=2` ★
Wie viele Wände die Mod **höchstens zählt** (pro naher Sprecher). Standard 3, Bereich 0..4. 0 = nicht zählen (dann
gilt jede Verdeckung als eine Wand, wie vor 8.0.30). Mehr Wände zählen kostet mehr Strahlen; mit `OcclusionWallMax`
unter 200 bringt eine dritte Wand nichts mehr.

### `OccSplit=1` ★
Verteilt die Strahlen der Mod auf **zwei Bilder (Frames)** statt alle in einem. Standard 1 (an), 0 = alte Art.
Jeder Sprecher wird trotzdem gleich oft geprüft; es soll nur Spitzen und Ruckler vermeiden. Empfehlung: an lassen.

## 4. Wie viel die Mod prüft (Leistung)

### `OccBudget=60`
Wie viele der **nächsten Sprecher** die genaue Prüfung bekommen („Fächer“ aus 5 Strahlen, dazu Raum- und
Umweg-Prüfung). Alle anderen bekommen einen einzelnen Strahl. Bereich 20..200, aber die Mod rechnet nur
15..60 in 1..4 Sprecher um: **60 = 4 Sprecher (Maximum), 20 = 1 Sprecher.** Werte über 60 bringen nichts.
Weniger = weniger Rechenarbeit im Spiel, aber ungenauer für Sprecher 2..4.

### `OccFast=2`
So viele der nächsten Sprecher werden **doppelt so oft** (20-mal pro Sekunde) geprüft, damit sich der Klang beim
Bewegen schnell anpasst. Standard 2, Bereich 0..4.

## 5. Feinheiten der Dämpfung

### `OccThin=80`
Eine **einzelne dünne Wand** (bis 40 cm, also normale Spieler-Wände) dämpft nur zu 80 %. Standard 80, Bereich
0..100. 100 = volle Dämpfung auch bei dünnen Wänden.

### `OccFloor=70`
Wenn das Hindernis **Boden oder Decke** ist (jemand ein Stockwerk über/unter dir), dämpft es nur zu 70 %.
Standard 70, Bereich 0..100.

### `OccSameBuilding=60`
Stehen du und der Sprecher **im selben Gebäude** (gleiches Fundament), dämpfen Innenwände höchstens 60 %.
Standard 60, Bereich 0..100. So bleibt man im eigenen Haus noch gut hörbar.

## 6. Weitere Schlüssel (selten nötig)

| Schlüssel | Standard | Bereich | Bedeutung |
|---|---|---|---|
| `OccNear` | 150 | 0..1000 cm | darunter (sehr nah) keine Dämpfung |
| `OccFar` | 400 | 0..2000 cm | ab hier volle Dämpfung, dazwischen ansteigend |
| `OccFanEdge` | 80 | 0..200 cm | wie breit der Fächer am Sprecher ist (weichere Kanten) |
| `OccDetourNear` / `OccDetourFar` | 150 / 300 | 50..500 / 50..800 cm | wie weit seitlich die Mod einen Umweg sucht |
| `OccDetourNearPct` / `OccDetourFarPct` | 30 / 60 | 0..100 % | Dämpfung bei nahem / fernem Umweg |

## 7. Prüfen, ob es wirkt

In der `plugin.cfg` (`Dokumente\Conan Exiles TeamSpeak plugin\`) `OcclusionDebug=1` setzen. Dann steht im
`plugin.log` pro Sprecher und Sekunde z. B.:

```
OCC-DBG cid=12 kind=1 amount=0.80 room=0.20 walls=2 wallS=1.50 -> gain=0.08 cutoff=600 relayW=0.00
```

`kind` 1 = durch die Wand, 2 = um die Ecke; `walls` = gezählte Wände, `wallS` = Wand-Faktor (nach `OcclusionWallMax`),
`gain` = Lautstärke-Faktor. Danach `OcclusionDebug=0` wieder setzen.
