# OpenTTD Warpzone Edition — changes for players

## 0.7.2

- The app is now called "OpenTTD": on Android (home screen and app list), on macOS (OpenTTD.app) and on PortMaster handhelds (OpenTTD.sh). The download files are named openttd-warpzone-…; saves, settings and mods stay where they were.

## 0.7.1

- The game is now listed as "OpenTTD Warpzone Edition", shown as an engine for Transport Tycoon Deluxe game files: it is OpenTTD, not the original game, and plays out of the box with the free OpenGFX sets.

## 0.7.0

- Now on macOS too, for Apple Silicon and Intel Macs. The first time, open the app with a right-click and "Open" (it is not notarized by Apple).
- The game is open source: its code is public at github.com/warpzone-gg/gamefork-openttd, and every release is built there for Linux, Windows, macOS, Android and PortMaster handhelds.
- If the game crashes, a short report (what went wrong, the game and system version, nothing personal) goes to Warpzone so the fault can be fixed.

## 0.6.0

- Online over Warpzone: "Online over Warpzone" in the main menu (or Host/Join in the launcher) opens rooms for up to 32 players. Host a game and your OpenTTD server opens behind a Warpzone room; friends join from the room list, by code or from the launcher, even when there is no direct connection between you (the game then goes through Warpzone's relay). OpenTTD's own multiplayer and server list keep working as before.
- Joining a room fetches the host's Warpzone mods by itself, so everybody plays with the same NewGRFs and scripts.
- Other players' views: in an online game, the seat menu (Esc or START) can show what the other players are looking at, split screen next to your own view, and switch back to only your own.
- Ranked matches: queue for a ranked duel or a four-player free-for-all. You play three years on a fresh map, the highest company value wins, and the result counts for your Warpzone rating.
- Warpzone mods: "Warpzone mods" in the main menu lists NewGRFs, AIs, game scripts, libraries, scenarios and heightmaps from the Warpzone mod repository. Add one and it shows up in the game's own lists right away; OpenTTD's Online Content stays available next to it.

## 0.5.0

- Warp mode: the launcher's ⚡ button (or Warp in the main menu) takes you straight into your last game, right where you stopped, or starts a new one with your last settings.
- The warp menu, the same in every Warpzone game: START on a controller or Esc opens it and pauses the game. Players (who plays which company, add or remove AI companies, take a company over from the AI or hand it back, colours), Game mode (game speed, economy, vehicles, towns, the next map's settings, AI opponents and their strength, all applied at once), Saves (save with a name, load, rename, delete; saved automatically before anything replaces the game), Switch game (warp to another Warpzone game everybody here can play), and Resume, Restart, Main menu, Quit.
- AI opponents out of the box: four AIs come with the game (SimpleAI, AdmiralAI, LuDiAI AfterFix, WrightAI), made into seven bots and rated against each other in hundreds of fast bot-vs-bot games, from Beginner to Master. New games start with three of them; choose how strong they are in the warp menu.
- Friends: the main menu's Friends shows your friends, who is online and what they play, friend requests and your friend code. "Let friends watch" opens your game to them, and they can watch it live from their Friends window. A friend's OpenTTD server can be joined from there too.
- Replays: every game is recorded and can be watched again under Replays in the main menu, with pause, faster and a month back or forward. Recording can be turned off in the warp menu.

## 0.4.0

- Local multiplayer for up to 12 players on one screen: plug in another controller and press START to join. Every player gets their own view of the map (split screen: side by side for two, a grid for more), their own cursor and their own windows and building tools, and plays their own company or shares one with others.
- Prefer taking turns? Switch the screen to hot-seat in the seat screen: one shared view, and a button on another player's controller hands it over.
- The seat screen (START on a controller, Esc on the keyboard): pick or start a company, watch, hand your company to the AI or take one back from it, add AI companies, remove companies, pause, save, join an online game or leave.
- If a controller drops out, the game pauses until it is back (any controller, any button). Online, the server pauses when a player loses the connection and carries on when they are back, and a player who lost the connection joins their company again by themselves.
- Now on Android (phones and tablets, touch: tap to click, drag to scroll the map, pinch to zoom, long press for the right click), on PortMaster handhelds, and set up for the Steam Deck (fullscreen, a larger interface, the on-screen keyboard opens for text fields).
- The Menu button now opens the seat screen (pause is in there); the controller hints at the bottom fit on one line.

## 0.3.0

- Play with a controller: the left stick moves the cursor, A clicks (hold to drag a railway or road), X is the right click, B cancels the tool or closes the front window. The right stick scrolls the map, LB/RB zoom, the triggers act as Ctrl and Shift. In a game the d-pad opens the railway, road, docks and airport menus, Y the landscaping tools, View the map and Menu pauses.
- Button hints in your controller's style (Xbox, PlayStation or Nintendo) appear at the bottom once you pick up the controller, and go away as soon as you use the mouse or keyboard again.
- Your progress follows your Warpzone player: games played, time played, best company value and rating, and a few interface settings. When another computer has newer progress, the game asks whether to use it (or always take the newest).
- After a game, its savegames can be uploaded to your account ("Upload", "Not now" or "Always"). In Load Game, saves from your other computers show up as "(cloud)": click one to download it, then load it as usual.
- Leaderboards for company value, performance rating and scenario goals (days to finish a game script's goals), and 12 achievements, from your first delivery to a £100 million company. They count for games without NewGRFs and cheats.

## 0.2.0

- Your Warpzone player: the main menu now starts with "Player", where you pick who plays from the players on this computer, make a new player (works offline, the name is claimed once you are online) or add your player from another device with a link code. The launcher's chosen player is picked for you.
- Every player has their own savegames, player name and starting company colours. Saves from before this update are copied to the first player.
- Display and sound follow the launcher's settings: borderless fullscreen, fullscreen or a window at the resolution you chose, and the music and effects volumes. Changes made in Game Options stay until you change them in the launcher.

## 0.1.1

- Fixed: the game closed right away instead of starting when launched from the Warpzone launcher.

## 0.1.0

- Transport Tycoon Deluxe arrives on Warpzone, as OpenTTD 15.3: build railways, roads, ship and air routes, compete with AI companies, or play online on OpenTTD's own servers.
- Comes with the free OpenGFX graphics, OpenSFX sounds and OpenMSX music, so it plays right away. Own the original Transport Tycoon Deluxe? Copy its data files into OpenTTD's baseset folder (see README-warpzone.txt) and choose them in Game Options.
- Saves and settings are the usual OpenTTD ones, so an OpenTTD you already have shares them.
- For Linux and Windows. Local multiplayer, Warpzone online rooms, accounts and the rest of Warpzone come in later updates.
