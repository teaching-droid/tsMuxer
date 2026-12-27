# Dual-Layer- und BD-R-XL-Authoring-Erweiterungen für tsMuxeR

Dieser Fork ergänzt jaminmc/tsMuxer um Authoring-Funktionen für mehrschichtige Medien
(BD-R/RE DL und BD-R XL). Alle sind optional; das Standardverhalten bleibt unverändert.

> **Neu bei Layer-Breaks?** [Der Layer-Break-Puffer](LAYER_BREAK_BUFFER_DE.md) erklärt mit
> Diagrammen, wie die Schutzzone den Film schützt und warum ein Block Nullen mitten im Image
> das Video nie beschädigt.

## Neue Optionen (Mux-Modus)

| Option | Zweck |
|--------|-------|
| `--disc-size=<bd25\|bd50\|bd100\|bd128 \| Bytes \| Sektoren mit s>` | Passt-auf-die-Disc-Prüfung. Bricht vor dem Muxen ab, wenn das geschätzte Image nicht auf die Ziel-Disc passt. Die Sektoren sind die „Free Sectors" der Disc, zum Beispiel `24438784s`. |
| `--allow-oversize` | Macht zusammen mit `--disc-size` aus einer Kapazitätsüberschreitung statt eines harten Fehlers nur eine Warnung. |
| `--layer-break-guard=<MB>` | Füllt `<MB>` nach jedem Layer-Break mit Nullen (der Anfang des nächsten Layers, wo Discs fehleranfällig sind), plus einen proportionalen Rand davor: ein Sechzehntel des Nachher-Werts (das 64:4-Verhältnis des ursprünglichen Entwurfs), mindestens 4 MB. 64 behält also die alten 4 MB davor, 288 ergibt 18 MB davor. Auf diesen Sektoren landen keine Dateidaten; die Datei, die den Break überquert (meist der Hauptfilm), bleibt eine logisch zusammenhängende UDF-Datei mit zwei Extents rund um die Lücke und spielt dank Read-Ahead ohne Pause weiter. Die Zone ist absichtlich asymmetrisch: Tests auf echter Hardware zeigten, dass der Defekt des nächsten Layers etwa 35 MB erreichen kann, während das Ende des vorigen Layers sauber ist; das Budget geht also dorthin, wo der Defekt liegt. Verwende `288` (der Standard der grafischen Oberfläche: deckt die gemeldeten Defektzonen von 35 bis 258 MB und den verschobenen Break von Discs mit Fehlerverwaltung ab). `0` richtet nur aus, ohne Füllung. Ohne Angabe ist die Option aus. |
| `--layer-break-guard-before=<MB>` | Optional. Legt die Zone VOR jedem Break eigenständig fest, statt des proportionalen Standardrands. Der Standard ist asymmetrisch, weil der gemessene Defekt am Anfang des nächsten Layers sitzt, aber manche Medien sind auch kurz vor dem Break schwach; hiermit lassen sich beide Seiten auffüllen. Nicht setzen, um den asymmetrischen Standard zu behalten. |
| `--layer-break-lbn=<Sektor[,Sektor...]>` | Legt den bzw. die Layer-Break-Sektor(en) fest. Ein Wert für BD-R/RE DL, zwei für 100-GB-BD-R-XL, drei für 128-GB-BD-R-XL (siehe unten). |
| `--inner-only` | Hält die Daten auf dem inneren Teil jeder Schicht und füllt den äußeren Rand der Disc mit Nullen. Eine MUXOPT-Option für eine `.iso`-Ausgabe, zusammen mit `--disc-size`, und eine Option von `--bdmv-to-iso`, dort ebenfalls mit `--disc-size`. Jede Schicht hält einen gleich großen Anteil zur Mitte der Disc hin: Nur die Schichtwechsel am äußeren Rand (der erste und der dritte) werden aufgefüllt, der zweite, in der Mitte, nicht. Bei einem direkten Mux wird die Disc zuerst in einen Ordner `<Name>.tsmuxer-inner-<Nummer>` neben dem Abbild gemuxt, und das Abbild wird daraus so angelegt, wie `--bdmv-to-iso --inner-only --3d-single-copy --original-order` es anlegt; das Laufwerk braucht dafür Platz für beides. Der Ordner wird am Ende entfernt und nur dann als gewöhnlicher Blu-ray-Ordner `<Name>.tsmuxer-inner` behalten, wenn das fertige Abbild nicht auf die Disc passt: einer je Abbild, denn ein späterer Lauf, dessen Abbild ebenfalls nicht passt, legt seine Disc an dieselbe Stelle (wo das nicht geht, wird sie in einem eigenen Ordner behalten, den der Lauf nennt), und ein Lauf, der das Abbild erstellt, meldet, dass die behaltene Disc noch da ist. Ersetzt `--layer-break-guard`; eine MUXOPT-Zeile mit beiden wird abgelehnt. Eine einschichtige Disc hat nichts aufzufüllen. |
| `--constant-iso-hdr` | Auch eine Option von `--bdmv-to-iso`: ein Abbild-Header, der weder von der Programmversion noch von der Uhrzeit abhängt, wie in einer MUXOPT-Zeile, sodass zwei Abbilder desselben Ordners Byte für Byte verglichen werden können. |
| `--meta-dir=<Ordner\|none>` | Der Titel der Disc und die Bilder, die ein Player wie die PS3 zeigt (BDMV/META/DL), aus diesem Ordner: `bdmt_eng.xml` und weitere, mit den Bildern, die sie nennen. Ohne die Option behält eine aus einer Blu-ray gemuxte Disc die der Quell-Disc; `none` schreibt keine. Auch eine Option von `--bdmv-to-iso`, wo sie die des Ordners ersetzt. |
| `--disc-size=<Größe>` mit `--bdmv-to-iso` | Optional. Die Disc, wie oben; mit ihren gesamten Free Sectors (`24438784s`) kann die Layer-Fit-Platzierung prüfen, ob eine Datei, die ganz hinter einen Break verschoben wird, noch auf die Disc passt. Ohne Angabe wird aus dem Break-Abstand eine konservative Kapazität abgeleitet. Die grafische Oberfläche übergibt den Wert automatisch. `--disc-capacity=<Sektoren>`, der ältere Name dieser Option, wird weiterhin gelesen. |
| `--original-order` | Optional, nur mit `--bdmv-to-iso`. Schreibt die Stream-Dateien in ihrer numerischen (Wiedergabe-)Reihenfolge statt der größten zuerst (die Navigationsdateien kommen immer zuerst); für Seamless-Branching-Discs, deren viele Segmente nahe an ihrer Wiedergabereihenfolge bleiben sollen. |
| `--no-layer-fit` | Optional, nur mit `--bdmv-to-iso`. Schaltet die Layer-Fit-Platzierung ab (siehe unten); die Datei, die die Schutzzone überquert, wird dann immer geteilt. |
| `--3d-single-copy` | Optional, nur mit `--bdmv-to-iso`. Speichert das Video einer 3D-Disc einmal statt zweimal (siehe unten). Standardmäßig aus: ohne die Option ist das Abbild Byte für Byte das, was es immer war. |
| `--keep-extra-files` | Optional, nur mit `--bdmv-to-iso`. Übernimmt alles aus der obersten Ebene des Quellordners ins Abbild, nicht nur `BDMV`, `CERTIFICATE` und `AACS`. Ohne die Option wird alles andere dort übersprungen, jeweils mit einer Zeile "skipping ..." im Log: Hilfsordner von Ripping-Programmen, Coverbilder und auch die Ordner, die manche Discs für ihre BD-J-Funktionen neben `BDMV` haben. Für ein originalgetreues Abbild einer solchen Disc diese Option verwenden. |

## Neuer Modus: `--bdmv-to-iso`

```
tsMuxeR --bdmv-to-iso [--layer-break-guard=<MB>] [--layer-break-lbn=<sector[,sector...]>] <BDMV_folder> <out.iso>
```

Packt einen vorhandenen, unverschlüsselten BDMV-Ordner byte-genau in ein UDF-2.50-BD-ROM-ISO,
ohne neues Muxen und ohne Umnummerieren. Jede `.bdjo`-, `.jar`-, `.clpi`- und `.mpls`-Datei,
`index.bdmv`, `MovieObject.bdmv` und die `CERTIFICATE/`-Kette werden unverändert kopiert,
sodass BD-J-Menüs und alle Clip- und Playlist-Verweise gültig bleiben (die Schutzzone
verschiebt nur UDF-Extents, die das Dateisystem vor dem Player verbirgt). Die
Navigationsdateien werden zuerst geschrieben, am Anfang der Schicht 0, dann die größte `.m2ts`,
damit der Hauptfilm über den Layer-Break läuft und die Schutzzone
bekommt (oder verwende `--original-order`, siehe die Optionen oben). MakeMKV-Hilfsordner
werden übersprungen.

Layer-Fit-Platzierung (standardmäßig aktiv): Wenn die Datei, die eine Schutzzone überqueren
würde, vollständig zwischen das Ende dieser Zone und die nächste Zone passt (und in die
Disc-Kapazität), wird sie im Ganzen jenseits des Breaks platziert, statt geteilt zu werden.
Zwei typische Gewinne: Eine Disc mit zwei großen Titeln (Kinofassung und Director's Cut)
bekommt einen Titel pro Layer mit dem Break sauber dazwischen, und die vielen Segmente einer
Seamless-Branching-Disc ordnen sich so an, dass der Break zwischen Segmente fällt, die
übliche Stelle für einen Layer-Break bei solchen Discs. Eine Datei, die größer als ein Layer ist,
überquert den Break weiterhin mit der Schutzzone darin, wie bisher.

Nach dem Bau melden das Log und eine Begleitdatei `<out.iso>.layerbreak.txt` die Position
jeder Schutzzone: den Sektorbereich der Nullen, die betroffene Datei, den Byte-Offset darin
und bei einer Stream-Datei die ungefähre Wiedergabezeit des Breaks. Beachte die im Abschnitt
zur grafischen Oberfläche beschriebene Seamless-Branching-Einschränkung: Innerhalb einer
Segmentdatei ist die Zeit relativ zum Segment.

### 3D-Discs: `--3d-single-copy`

Eine 3D-Blu-ray speichert ihr Video EINMAL und gibt ihm drei Namen. Die Basisansicht und die
abhängige Ansicht werden in Blöcke zerlegt und abwechselnd geschrieben, und genau dieser eine
Sektorenlauf ist das, was die `.ssif` benennt. Dieselben Sektoren werden noch einmal als zwei
`.m2ts` angesprochen: eine benennt nur die Basisblöcke, die andere nur die abhängigen. Ein
2D-Player öffnet die Basis-`.m2ts` und sieht den Rest nie. Drei Dateinamen, eine Kopie der Daten.

Werden alle drei über ihren Namen kopiert, landet das Video zweimal im Abbild und dieses wird
etwa doppelt so groß. Deshalb passt eine 3D-Disc, die von einer BD50 stammt, nicht wieder auf
eine BD50. `--3d-single-copy` schreibt es einmal, so wie die Quelldisc es hält, und die drei
Namen zeigen wieder auf dieselben Sektoren.

```
tsMuxeR --bdmv-to-iso --3d-single-copy <BDMV_Ordner> out.iso
```

Beide dafür nötigen Angaben stehen auf der Disc selbst, es wird also nichts geraten: die
Clip-Info-Datei nennt die Blockgrenzen, die Playlist nennt die beiden zusammengehörenden Clips.
Eine Gruppe, deren fünf Dateien nicht vollständig vorliegen oder deren beide Ansichten nicht in
gleich viele Blöcke zerlegt sind, wird in Ruhe gelassen und unverändert kopiert.

Ohne die Option ändert sich gar nichts. Der Build meldet nur, was er gefunden hat, und weist auf
die Option hin.

Wiedergabeziel: Software-Player (VLC, libbluray, Kodi, PowerDVD) sind die zuverlässige
Umgebung für eine selbst erstellte BD-J-Disc. Manche Standalone-Player schränken BD-J auf
beschreibbaren Medien ein.

## Aus einem vorhandenen ISO arbeiten

tsMuxeR bearbeitet ein ISO nie direkt, liest es aber direkt: Gib das Image als Quelle von
`--bdmv-to-iso` an, und tsMuxeR liest die Disc-Struktur darin, ohne es einzubinden oder zu
entpacken. Das geht genauso unter Windows 7, das ein Image ohne zusätzliche Software nicht
einbinden kann:

```
tsMuxeR --bdmv-to-iso --layer-break-guard=64 --layer-break-lbn=<Sektor[,Sektor...]> Film.iso Ausgabe.iso
```

tsMuxeR schreibt in einem Durchgang ein neues ISO mit Schutzzone, byte-genau und ohne neues
Muxen. Die Ausgabe muss eine andere Datei sein als das Image, aus dem gelesen wird. Ein als
Laufwerk eingebundenes Image oder ein Disc-Ordner geht wie bisher. Das funktioniert nur mit
unverschlüsseltem Material: tsMuxeR prüft zuerst jede `.m2ts`- und `.ssif`-Datei und lehnt
einen Ordner oder ein Image, dessen Stream-Dateien noch verschlüsselt sind, ab, bevor etwas
geschrieben wird. Diesen Schritt brauchst du nur, wenn du auf Dual-Layer-
oder BD-R-XL-Medien brennst und die Layer-Break-Schutzzone willst. Ein Single-Layer-Image,
das bereits läuft, kannst du direkt brennen.

## WICHTIG: Welche Zahlen gehören in `--layer-break-lbn`?

`--layer-break-lbn` ist der Sektor, an dem das Laufwerk physisch von einem Layer auf den
nächsten wechselt, in LBA-Sektoren zu 2048 Byte. Ein beschreibbarer BD-Rohling verteilt seine
Nutzkapazität gleichmäßig auf die Layer, also sind die Break-Sektoren einfache Bruchteile
der Gesamtsektoren der Disc:

```
BD-R/RE DL  (2 Layer): Gesamt / 2
BD-R XL 100 (3 Layer): Gesamt / 3  und  Gesamt * 2 / 3
BD-R XL 128 (4 Layer): Gesamt / 4,  Gesamt * 2 / 4,  Gesamt * 3 / 4
```

Für eine Standard-50-GB-BD-DL ist das `24.438.784 / 2 = 12.219.392` (25 GB pro Layer). Bei
einer 100-GB-BD-R-XL mit Gesamt `48.878.592` sind die beiden Breaks `16.292.864` und
`32.585.728`; dieselbe Disc mit Fehlerverwaltung meldet `47.305.728` und bricht bei
`15.768.576` und `31.537.152`. Deshalb muss die Gesamtzahl von der Disc im Laufwerk kommen.

### Die Falle (unbedingt beachten)

Die Gesamtsektoren müssen aus der vollen formatierten Kapazität der Disc kommen, nicht aus
irgendeinem beliebigen API-Wert. Beispiel von einem echten Verbatim BD-R DL:

| Quelle | Gesamtsektoren | / 2 | richtig? |
|--------|----------------|-----|----------|
| ImgBurn „Disc Information, Free Sectors" | **24.438.784** | **12.219.392** | ja, der echte Break |
| Windows IMAPI `TotalSectorsOnMedia` | 23.652.352 | 11.826.176 | nein für eine BD-R DL: 23.652.352 ist die Kapazität mit Fehlerverwaltung (BD-RE DL), 0,8 GB zu früh |

![Die Layer-Break-lbn-Falle: die volle formatierte Disc-Kapazität verwenden](img/buffer_trap_de.png)

Ein falscher (zu kleiner) Wert legt die Schutzzone etwa 0,8 GB vor den echten Layer-Wechsel.
Dann liegen doch Videodaten auf den fehleranfälligen Sektoren, also genau das, was die
Schutzzone verhindern soll. Verwende die volle formatierte Kapazität der Disc (ImgBurn
„Free Sectors" oder den formatierten bzw. maximalen Deskriptor von `READ FORMAT CAPACITIES`)
und teile sie durch die Layer-Anzahl.

Ein übergeordnetes Tool sollte diese Zahl vom Laufwerk lesen und an `--layer-break-lbn`
übergeben; tsMuxeR selbst spricht den Brenner nie an. Die grafische Oberfläche enthält einen
kleinen Rechner, der den ImgBurn-Wert „Free Sectors" für dich in die Break-Sektoren
umrechnet.

## Empfohlener Ablauf (mehrschichtige Disc mit Menüs und Schutzzone)

1. Lies die volle Kapazität der Ziel-Disc aus (zum Beispiel ImgBurn „Free Sectors"). Teile
   durch die Layer-Anzahl, um den bzw. die Break-Sektor(en) zu erhalten. Für eine
   Standard-50-GB-Disc ist das `12.219.392`.
2. `tsMuxeR --bdmv-to-iso --layer-break-guard=64 --layer-break-lbn=<Sektor[,Sektor...]> "<BDMV-Ordner>" Ausgabe.iso`
3. Brenne die `Ausgabe.iso` mit Verify. Der Layer-Break ist medienfest, der Brenner wechselt
   also am selben Sektor die Layer, und die Schutzzone landet exakt darauf.

## In der grafischen Oberfläche (der Reiter „BDMV folder -> ISO")

Die grafische Oberfläche bietet dieselben Funktionen ganz ohne Kommandozeile. Auf dem Reiter
„BDMV folder -> ISO":

- **BDMV folder and output ISO.** Wähle als Ordner das Wurzelverzeichnis der Disc, das
  `BDMV/` (und `CERTIFICATE/`) enthält. Ein eingebundenes ISO-Laufwerk lässt sich genauso
  als Ordner verwenden.
- **Disc-Typ mit vorausgefüllten Free Sectors.** Wähle die Disc aus der Liste (BD-R DL 50 GB,
  BD-RE DL 50 GB, BD-R XL 100 GB, BD-R XL 128 GB); die standardmäßigen „Free Sectors" werden
  automatisch eingetragen und **gesperrt**, sodass du ImgBurn nicht ausführen musst und den
  Wert nicht versehentlich änderst. Die Break-Sektoren werden für dich berechnet. BD-R DL und
  BD-RE DL sind getrennte Einträge, weil sie sich unterscheiden: eine leere BD-R DL fasst
  24.438.784 Sektoren (volle Kapazität), eine BD-RE DL dagegen 23.652.352 (sie reserviert
  Ersatzbereich für die Fehlerverwaltung). Ist deine Disc nicht standardmäßig (eine neu
  formatierte BD-RE oder eine ohne Fehlerverwaltung gebrannte BDXL), setze das Häkchen bei
  **Enter Free Sectors manually (advanced)**, um das Feld zu entsperren und den Wert
  einzugeben, den ImgBurn für deine konkrete Disc anzeigt.
- **Layer-break guard (after break).** Die Größe der Schutzzone in MB, mit einem farblich
  hervorgehobenen Hinweis. Der Standard ist 288 MB: gemeldete echte Defektzonen häufen sich
  um 35, 64 und 258 MB, und auf einer Disc mit Fehlerverwaltung kann der wahre Layer-Wechsel
  bis zu 128 MB hinter dem berechneten Break liegen; 288 deckt all das ab. Seltene Medien mit
  Defektzonen über 1 GB brauchen einen größeren Wert (das Feld akzeptiert bis zu 9999). Setze
  das Häkchen bei **Also fill before the break (advanced)**, um ein zweites Feld einzublenden
  und auch die Zone vor dem Break aufzufüllen, für Medien, die auf beiden Seiten des
  Übergangs schwach sind.
- **Keep original file order (seamless branching).** Normalerweise werden die Dateien mit der
  größten zuerst geschrieben (nach den Navigationsdateien, die immer zuerst kommen), damit der Hauptfilm auf dem Layer-Break liegt und die
  Schutzzone bekommt. Discs mit Seamless Branching speichern den Film als viele
  Segmentdateien, die nacheinander abgespielt werden; mit diesem Häkchen bleiben die Dateien
  in ihrer numerischen (Wiedergabe-)Reihenfolge, sodass die Segmente physisch nah an der
  Reihenfolge liegen, in der sie abgespielt werden, wie auf der Original-Disc. In beiden Modi
  gilt: Passt die Datei, die den Break überqueren würde, vollständig auf den nächsten Layer,
  wird sie dort im Ganzen platziert; der Break fällt dann sauber zwischen zwei Dateien, statt
  eine zu teilen. So wird ein Layer-Break üblicherweise platziert.
- **Include all files from the folder (not just BDMV).** Ohne dieses Häkchen kommen nur die
  Disc-Ordner (`BDMV`, `CERTIFICATE`, `AACS`) ins Abbild; alles andere in der obersten Ebene
  des Ordners wird mit einer Zeile "skipping ..." im Log übersprungen. Manche Discs haben
  neben `BDMV` Ordner für ihre BD-J-Funktionen, und ein originalgetreues Abbild einer solchen
  Disc braucht sie: dann das Häkchen setzen. Entspricht `--keep-extra-files`.
- **Layer-Break-Bericht.** Nach dem Bau zeigt das Log, wo jede Schutzzone gelandet ist:
  welche Stream-Datei, der Byte-Offset darin und (bei einem normalen Film aus einer einzigen
  Datei) die Wiedergabezeit, damit du weißt, wo du auf einem Player stichprobenartig prüfen
  kannst. Dieselben Informationen werden neben dem Image als `<name>.iso.layerbreak.txt`
  gespeichert. Aktuelle Einschränkung: Bei einer Seamless-Branching-Disc ist die angezeigte
  Zeit die Position innerhalb dieser Segmentdatei, nicht innerhalb des ganzen Films. Eine
  Zeit für den ganzen Film müsste den Playlists der Disc vertrauen, und viele Discs enthalten
  Playlists, die nicht der Film sind; das Tool meldet daher das Segment und lässt dich die Stelle
  stattdessen über die Kapitel finden.
- **Fit estimate.** Eine Live-Anzeige zeigt die geschätzte Image-Größe im Verhältnis zur
  Disc-Kapazität an, während du Ordner, Disc-Typ, „Free Sectors" und Schutzzone einträgst:
  grün, wenn es passt (und wie viel Platz übrig bleibt), rot, wenn nicht (und um wie viel).
  Die Schutzzone fließt in die Schätzung ein; eine größere Zone aktualisiert die Anzeige also
  sofort.
- **Build ISO** führt denselben `--bdmv-to-iso`-Befehl mit diesen Werten aus.

## Seamless Branching: Was es ist und was es beeinflussen kann und was nicht

Auf der Disc ist ein Film mit Seamless Branching nicht eine Datei: Er besteht aus vielen
Segmentdateien (`00001.m2ts`, `00002.m2ts`, ...). Die Playlists sind kleine Skripte, die
sagen „spiele Segment 3, dann 7, dann 12"; die Kinofassung nimmt einen Pfad, der Director's
Cut einen anderen, wobei sie die meisten Segmente teilen. Das „Nahtlose" passiert zur
Wiedergabezeit im Puffer des Players. Es ist Choreographie, nichts, das in den Bytes anders
gespeichert wäre.

**Was das Branching beeinflusst: die Platzierung, nicht die Korrektheit.** Der Bau schreibt
die Dateien normalerweise mit der größten zuerst, auf einer Branching-Disc landen die
Segmente also nach Größe statt nach Wiedergabereihenfolge sortiert, was auf einem langsamen
Laufwerk etwas Suchweg kostet; genau dafür ist die Option „Keep original file order" da. Mit
der Layer-Fit-Platzierung fällt der Break so oder so zwischen zwei Segmente, die
übliche Stelle für einen Layer-Break bei solchen Discs. Und die Wiedergabezeit im
Layer-Break-Bericht ist relativ zu der Segmentdatei, die er nennt, nicht zum ganzen Film
(siehe den Hinweis zum Bericht oben).

**Was das Branching nicht beeinflussen kann: die Verifikation.** Die Schutzzonen-Prüfung
liest rohe 2048-Byte-Sektoren an den Break-Positionen und stellt eine einzige Frage: Sind
diese Bytes null? Ob die umgebenden Daten zu einer großen Filmdatei gehören, zu Segment 47
einer Branching-Disc oder zur Lücke zwischen zwei Segmenten: Ein Nullband an einer
Disc-Position ist ein physischer Fakt, unabhängig von jeder darüberliegenden
Wiedergabelogik. Die Inhaltsprüfung hasht jede Datei auf beiden Seiten; eine Branching-Disc
hat schlicht mehr Dateien in der Liste, und die Playlist-Choreographie, die sie zur
Wiedergabezeit zusammenfügt, ändert kein einziges Byte in irgendeiner Datei. Wenn jedes
Segment identisch hasht, hat der Inhalt überlebt, in welcher Reihenfolge auch immer
irgendeine Fassung die Segmente abspielt.

Eine Analogie: Stell dir den Versand einer Kiste Bücher vor. Die Schutzzonen-Prüfung
bestätigt, dass das Schutzpolster an der richtigen Stelle in der Kiste sitzt, egal welche
Bücher es umgeben. Die Inhaltsprüfung vergleicht jedes Buch Seite für Seite mit der
ursprünglichen Versandliste. Seamless Branching ist die Tatsache, dass der Leser später in
einer Wähl-dein-eigenes-Abenteuer-Reihenfolge zwischen den Büchern springen wird; das ist
ein Leseverhalten, und es kann weder ändern, was in der Kiste ist, noch ob das Polster an
seinem Platz sitzt.

## Standard-Kapazitäten, die die Oberfläche vorausfüllt

Die Disc-Typ-Auswahl trägt diese „Free Sectors" einer leeren Disc ein (2048-Byte-Sektoren),
dieselben Zahlen, die ImgBurn für eine normale leere Disc anzeigt, und sperrt das Feld, damit
der Wert nicht versehentlich geändert wird:

| Disc | Free Sectors | Genutzte Layer | Hinweis |
|------|-------------|------|---------|
| BD-R DL 50 GB | 24.438.784 | 2 | einmal beschreibbar, volle Kapazität |
| BD-RE DL 50 GB | 23.652.352 | 2 | wiederbeschreibbar, reserviert Ersatzbereich für die Fehlerverwaltung |
| BD-R XL 100 GB | 48.878.592 | 3 | BDXL, volle Kapazität |
| BD-R XL 100 GB, nur die ersten 2 Layer | 32.585.728 | 2 | 66 GB auf einer 100-GB-Disc |
| BD-R XL 128 GB | 62.500.864 | 4 | BDXL, volle Kapazität |

**Gleiche die Zahl mit deiner eigenen Disc ab.** Dieselbe Disc-Größe gibt es mit zwei
verschiedenen Kapazitäten, und der Layer-Break wird aus genau der Zahl im Feld berechnet:
die falsche setzt die Schutzzone an die falsche Stelle. Eine Disc mit Fehlerverwaltung hält
1 GiB pro Layer als ISA/OSA-Ersatzbereich zurück und meldet stattdessen **47.305.728**
(100 GB), **60.403.712** (128 GB) oder **23.652.352** (BD-RE DL). Beide Varianten wurden
hier auf physischen Discs gemessen, keine davon lässt sich voraussetzen. Zeigt ImgBurn etwas
anderes als den eingetragenen Wert, setze das Häkchen bei **Enter Free Sectors manually
(advanced)** und gib die Zahl von ImgBurn ein.

Auf einer 100-GB-Disc entspricht 1 GiB pro Layer 524.288 Sektoren. Die falsche der beiden
100-GB-Zahlen verschiebt den berechneten Break also um ein volles GiB gegenüber dem echten,
weit mehr, als jede Schutzzone abdeckt.

### 66 GB auf einer 100-GB-Disc

Eine 66-GB-BD-R gibt es nicht, und viele Player kommen mit zwei Layern besser zurecht als
mit drei. Eine 100-GB-Disc nur über ihre ersten beiden Layer zu nutzen, ist deshalb ein
verbreiteter Kompromiss. Genau dafür ist der Eintrag **nur die ersten 2 Layer** da: zwei
Drittel der Disc, wodurch der eine benötigte Break auf der echten ersten Layer-Grenze der
Disc liegt (`48.878.592 / 3 = 16.292.864`, und `32.585.728 / 2` ist derselbe Sektor), und
der dritte Layer bleibt unbeschrieben. Die Platzabschätzung und die Layer-Fit-Platzierung
behandeln die Disc als 66-GB-Disc, und `--inner-only` füllt auf 66 GB statt auf die ganze
Disc auf.

Es bleibt BD-R-XL-Medium, die Warnung zur Player-Kompatibilität gilt also weiterhin.

## Discs mit Fehlerverwaltung (auf echter Hardware gemessen)

Eine BD-R DL, die MIT Fehlerverwaltung (Ersatzbereichen) formatiert wurde, verhält sich
anders als eine ohne, und beide Effekte wurden auf einer echten gebrannten Disc gemessen,
nicht aus einem Datenblatt übernommen:

- **Kapazität.** Die Ersatzbereiche verringern die Free Sectors um exakt ihre Größe. ImgBurns
  Disc Definition Structure listet sie in Clustern zu 32 Sektoren; der `TDP`-Wert in ImgBurns
  Format Capacities ist die Summe der Ersatzbereiche (zum Beispiel `TDP: 24576` Cluster =
  786.432 Sektoren = die exakte Differenz zwischen 24.438.784 und 23.652.352). Eine BD-R DL
  mit Fehlerverwaltung nutzt daher den Kapazitätseintrag der BD-RE DL.
- **Der Layer-Wechsel liegt NICHT bei Kapazität geteilt durch Layer-Anzahl.** Die
  Ersatzbereiche können ungleich auf die Layer verteilt sein (eine echte ImgBurn-Formatierung
  ergab ISA0 4.096 + OSA0 6.144 auf Layer 0, aber ISA1 8.192 + OSA1 6.144 auf Layer 1). Jeder
  Layer fasst dann unterschiedlich viele Nutzdaten, und der wahre Wechsel liegt bei
  `Layer-Größe minus (ISA0+OSA0) x 32` Sektoren; auf einer physischen Disc wurde er 128 MB NACH
  Kapazität/2 gemessen (ein Lesezeit-Scan zeigt die Refokus-Pause des Laufwerks am Übergang).
  BDXL-Formatierungen mit 100/128 GB haben symmetrische Ersatzbereiche pro Layer, dort stimmt
  die gleichmäßige Teilung exakt.
- **Was tun.** Nichts Besonderes: Die Standard-Schutzzone von 288 MB deckt den verschobenen
  Wechsel mit Reserve ab, und das wurde von Anfang bis Ende verifiziert (die Disc spielt
  ohne Pause über den Übergang). Nur wenn du auf einer Disc mit Fehlerverwaltung eine kleine
  eigene Schutzzone verwendest, solltest du den Break mit `--layer-break-lbn` nach der Formel
  oben manuell setzen.
- **Kompromisse der Fehlerverwaltung bei Video.** Das Laufwerk verifiziert beim Schreiben und
  lagert schlechte Cluster selbstständig in die Ersatzbereiche um, was die Brenngeschwindigkeit
  ungefähr halbiert. Ein umgelagerter Cluster liegt physisch woanders; ihn während der
  Wiedergabe zu lesen erzwingt eine Kopfbewegung. Daten-Discs stört das nicht, aber für Video
  liefert ein normaler Brand (ohne Fehlerverwaltung) mit Schutzzone das flüssigere Ergebnis.
  Fehlerverwaltung und Schutzzone lösen verschiedene Probleme: Das Umlagern erhält die Daten,
  die Schutzzone hält das Bild ohne Kopfbewegungen am Laufen.

## Schutzzonen-Größe auf der gebrannten Disc (Sektor-Ausrichtung)

Die Schutzzone füllt immer ganze 2048-Byte-Sektoren und beginnt am Ende des letzten
Datenbereichs des Films, nicht an einem exakten Byte-Offset. Die Nullzone rund um den
Layer-Break richtet sich daher an Sektor- und Extent-Grenzen aus: Auf einer fertigen Disc
entspricht sie dem eingestellten Wert sehr genau (bis auf etwa 1 MB), aber nicht bis aufs
Byte, und sie fällt eher gleich groß oder etwas größer aus, nie nennenswert kleiner. Ein
eingestellter Wert von 160 MB pro Seite kann also als etwa 160,2 MB zurückgelesen werden.
Das ist normale Ausrichtung, kein Fehler. Da die Schutzzone in der Größenordnung von zig bis
hunderten MB liegt und den etwa 35 MB großen Defektbereich am Layer-Übergang abdeckt, hat
eine Abweichung von unter 1 MB keinen Einfluss auf die Wiedergabe. Wenn die Nullzone auf
einer fertigen Disc also nicht exakt dem eingegebenen Wert entspricht, ist das zu erwarten.

## Leserate

Ein Player liest eine Disc mit einer Rate, die eine Obergrenze hat, und eine Disc darf nie mehr
verlangen. Jedes Paket einer Blu-ray-Disc trägt die Zeit, zu der es fällig ist, so lässt sich
die Rate, die eine Disc verlangt, Paket für Paket messen. Die Grenzen des Formats gelten für
den Transport Stream ohne den 4-Byte-Zeitstempel jedes Pakets:

| Disc | Leserate | `--maxbitrate=` |
|---|---|---|
| Blu-ray (HD) | 48 Mbit/s | `48000` |
| UHD, 66 oder 100 GB | 109 Mbit/s | `109000` |
| UHD, Zone mit hoher Übertragungsrate einer 66- oder 100-GB-Disc | 127,9 Mbit/s | `127900` |
| UHD, 50 GB, oder die innere Zone einer 66- oder 100-GB-Disc | 81,7 Mbit/s | `81700` |
| UHD, innere Zone einer 50-GB-Disc | 64 Mbit/s | `64000` |

UHD-Titel werden mit 109 Mbit/s gemastert, manche 100-GB-Titel mit 127,9. tsMuxeR berechnet die
Zeit jedes Pakets selbst und übernimmt nicht das Tempo der Quelle, deshalb kann ein Remux in
kurzen Spitzen mehr verlangen als seine Quelle, auch wenn die Quelle ihre Grenze eingehalten
hat. tsMuxeR sagt das nach dem Mux, mit der schnellsten Rate und dem Anteil der Pakete über der
Grenze.

`--maxbitrate` hält eine Disc auf einer Rate: Keine Sekunde verlangt dann mehr. Der
Blu-ray-Reiter der Oberfläche tut das standardmäßig, mit 109 Mbit/s für UHD. Eine Disc wird
gegen die mit `--maxbitrate` angegebene Rate geprüft, oder gegen den Wert ihrer Art, wenn keine
angegeben ist. Liegen die eigenen Spitzen des Videos über der Rate, kommen seine Bilder zu spät
beim Player an, und tsMuxeR sagt das: Dann hilft nur eine Neukodierung mit begrenzter
Spitzenbitrate.

Für eine Disc zum Brennen sind 109 Mbit/s (UHD) und 48 Mbit/s (HD) die sichere Wahl. Viele
Player können eine BD-R-XL-Disc gar nicht lesen (siehe unten).

## BD-R XL (100 / 128 GB): Player-Kompatibilität

Viele Blu-ray-Player können 100- oder 128-GB-BD-R-XL-Discs gar nicht lesen, und es gibt
keine Garantie, dass ein bestimmter Player es kann. Wenn du das Image bei etwa 66 GB (den
ersten beiden Layern) hältst und die Disc finalisierst, steigen die Chancen bei manchen
Playern, aber auch 66 GB spielen nicht garantiert. Die vollen 100 oder 128 GB brauchen einen
aktuellen Player, der beschreibbare Medien mit hoher Kapazität ausdrücklich unterstützt.
Verbatim-Medien und langsames Brennen (2x) liefern die zuverlässigsten Ergebnisse. Das ist
eine Grenze des Players, nicht des ISO, also am besten am eigenen Gerät testen.
