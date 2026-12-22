#!/bin/bash
# PortMaster launcher: Transport Tycoon Deluxe (OpenTTD, Warpzone build).
XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi
source "$controlfolder/control.txt"
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR="/$directory/ports/transporttycoon"
cd "$GAMEDIR" || exit 1
mkdir -p "$GAMEDIR/home"
export HOME="$GAMEDIR/home"
export XDG_DATA_HOME="$GAMEDIR/home/data" XDG_CONFIG_HOME="$GAMEDIR/home/config"
export LD_LIBRARY_PATH="$GAMEDIR/libs:$LD_LIBRARY_PATH"
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
# The game reads the controller itself (stick cursor, A click, d-pad build menus).
export WARPZONE_HANDHELD=1
[ "${ANALOG_STICKS:-2}" = "0" ] && export WARPZONE_DPAD_CURSOR=1

$ESUDO chmod +x "$GAMEDIR/transport-tycoon-deluxe"
./transport-tycoon-deluxe -r "${DISPLAY_WIDTH}x${DISPLAY_HEIGHT}" -m null > "$GAMEDIR/log.txt" 2>&1

$ESUDO systemctl restart oga_events 2>/dev/null &
type pm_finish >/dev/null 2>&1 && pm_finish
printf "\033c" > /dev/tty0 2>/dev/null
