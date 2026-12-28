# Analysis files a player wrote for itself

Two `ANLZ0000.DAT` files as a Pioneer player wrote them on 28 December 2026 onto a stick, for two
tracks Seabass had imported with their analysis files in another folder (#550). The player found
nothing in the folder it computes from the track's path, analysed the track as far as it does
without rekordbox, and left this behind: PPTH, PVBR, an empty PQTZ, PWAV and PWV2, two empty
legacy cue lists, and no `.EXT`.

Changed for the fixture: the path in PPTH (the real song names) is an invented one, and each file
lies in the folder that path gives (`anlzFolderFor()`), as the originals did for theirs. Every
other byte is the player's, header and waveforms included.

- `P076/0001FF6E/ANLZ0000.DAT`: `/Contents/Seabass Test/Invented Artist/Stub One.mp3`
- `P07C/0001B3F0/ANLZ0000.DAT`: `/Contents/Seabass Test/Invented Artist/Stub Two.mp3`
