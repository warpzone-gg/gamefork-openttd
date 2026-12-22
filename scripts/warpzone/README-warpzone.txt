Transport Tycoon Deluxe on Warpzone
===================================

This is OpenTTD, the open-source remake of Transport Tycoon Deluxe
(GPL version 2, see COPYING.md), packaged for the Warpzone launcher.

It plays out of the box with the free OpenGFX, OpenSFX and OpenMSX sets that
come with it. To use the original Transport Tycoon Deluxe graphics, sounds and
music instead, copy the data files of your own copy of the game (for example
TRG1R.GRF, TRGCR.GRF, TRGHR.GRF, TRGIR.GRF, TRGTR.GRF, SAMPLE.CAT and the
gm/ folder; Windows or DOS edition) into the "baseset" folder of your
OpenTTD personal folder and pick them in Game Options:

  Linux:   ~/.local/share/openttd/baseset/
  Windows: Documents\OpenTTD\baseset\
  macOS:   ~/Documents/OpenTTD/baseset/

Settings and downloaded content live in that personal folder too, so an
existing OpenTTD installation shares them. Savegames belong to your Warpzone
player (the "Player" row in the main menu) and live in the Warpzone folder:
<Warpzone home>/saves/<player>/transport-tycoon-deluxe/ (Linux
~/.local/share/warpzone, Windows %APPDATA%\warpzone). Saves from before
version 0.2.0 were copied there for the first player; the originals stay.

Display mode, resolution and volumes come from the Warpzone launcher's
settings whenever you change them there.

libwarpzone (MIT or Apache-2.0) is linked in; its licences and third-party
notices are in licenses/libwarpzone/.

Source of this build: https://github.com/warpzone-gg/gamefork-openttd, an
independent, AI-led fork of OpenTTD 15.3 (https://www.openttd.org). It is not
affiliated with or endorsed by the OpenTTD team.
