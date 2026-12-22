# Changelog

## 0.2.2

Small hotfix with security fixes. Multiplayer is still experimental.

Everyone in a multiplayer game needs 0.2.2: it does not play with 0.2.1.

- Multiplayer: only the host's aim assist settings apply. Before, another player, even one still in the menu, could change them for the others.
- Multiplayer: stronger encryption keys (P-384).
- Damaged or tampered disc images, EBOOTs and subtitle files are refused or handled safely.
- A failed .iso unpack no longer leaves its files behind.

## 0.2.1

**Multiplayer is still experimental.** This release makes it easier to connect, but it has only been tested between simulated PCs, not two real ones, so expect problems. Please report what works and what doesn't in the GitHub issues, with `swbes.log` from each PC.

Everyone needs 0.2.1: it does not see 0.2.0 games.

- PCs on the same network now find each other through most firewalls, without typing addresses.
- F1 > Multiplayer shows how to play step by step, what is optional, and what only internet or VPN play needs. The status says what to do about a problem.
- A warning in Ad Hoc when Windows Firewall blocks the game.
- Other PCs still find this one for 10 minutes after the Multiplayer tab is closed.
- A mistyped address or PC name is reported, and no longer freezes the menu.
- Linux: says when `libgcrypt` is missing instead of finding nobody.

## 0.2.0

**Experimental: LAN multiplayer.** It has only been tested with two copies on one PC so far, so expect problems. Testers are wanted: please report what works and what doesn't in the GitHub issues, with `swbes.log` from each PC. Setup is in the README (LAN multiplayer).

- Multiplayer > Ad Hoc plays between PCs on the same network, or over a VPN such as Tailscale (F1 > Multiplayer > Other PCs).
- F1 > Multiplayer: name, password, other PCs, connection status, your address to share (Copy), and an Allow button when Windows Firewall blocks the game.
- Traffic is encrypted. Players need the same password, version and mods to see each other's games.
- Over the internet without a VPN: set a password; the host's router port is opened by UPnP where the router allows it.
- In a network game only the host can use cheats, and the host's aim assist settings apply to everyone.
- A key on two binds is only flagged when one mode uses both (#7).
- The game draws its own mouse pointer in menus (#7).
- Hardened file access: the game can only write to its own save folder.

## 0.1.10

Hotfix for 0.1.9 control binds.

- Ground vehicle boost has its own bind (F1 > Controls > Vehicles), taken from Jump on first run (#7).
- Weapon 1-5 binds are labelled Primary 1-2 and Secondary 1-3 (#7).
- The ship's Cycle target bind is labelled Lock on / cycle target, and the controls help shows that key for Lock On (#7).

## 0.1.9

- Pause menu: Respawn and Restart no longer quit to the main menu (#8).
- Fixed a stack overflow crash in long battles (#8).
- Turrets: the aim key or the mouse wheel steps the scope zoom, and the zoom prompt shows that key.
- New bind: Aim / zoom (toggle).
- Binds can use WheelUp or WheelDown. Right click a bind to clear it.
- F1 > Controls is split into On foot, Vehicles, Starfighters and Menus.
- Aim assist has a Health bars only choice: target health bars stay, with no aim help.
- Change seat moves one seat per press; in a ship's pilot seat it kept changing while held.
- Autopilot no longer starts a transition while its prompt is shown.
- Letting go of aim on a scope with several zoom levels leaves the scope.
- Aim no longer boosts ships and tanks; boost is Space (pad A).

## 0.1.8

- Starfighters have their own binds (F1 > Controls, "Ship: ..."): nose up/down, turn, throttle and boost.
- Alt no longer opens the window menu and pauses the game.
- Jet packs fire once per press instead of twice (#7).
- Aim assist is now two options (F1 > Options): Aim assist on foot, Vehicle aim assist in vehicles. Turning either off no longer pulls shots onto targets.
- Leaving Vehicle aim assist on is recommended: without it, vehicle aiming is very hard.
- Camera recenter option (F1 > Options): off keeps the view where you aimed it.
- Title screen prompt shows your key in every language.
- Fixed a crash while loading (#5).
- Closing a campaign popup with Space no longer makes you jump.
- Cutscenes with on-screen text (the act intros) show it in the chosen language.

## 0.1.7

I can't read the other languages, so their in-game support is limited, e.g. some glyphs might not display properly.

- Language (F1 > Options): English, French, Spanish, German or Italian. Changing it restarts the game.
- Cutscenes play in the chosen language, with subtitles (can be turned off in Options).
- HD Font: no more gaps inside words, and shadows line up with the text.

## 0.1.6

This update changes a lot, so it may be less stable than 0.1.5. If you hit problems, 0.1.5 is still available.

- Widescreen (Options): on wider screens, up to 32:9, the 3D view widens and the HUD stays 16:9 in the middle.
- HD Font mod, included and off by default: game text in a sharp font. Turn it on under F1 > Mods.
- Mods: `on=0` in a mod's mod.ini keeps it off until it is switched on.
- UI filtering: new Original and Upscaled choices.
- Faster: the game's vector maths and indirect calls run with less overhead.
- Audio: short gaps when the game hitches are filled instead of cutting out.
- High frame rates: walking no longer stalls on flat ground.

## 0.1.5

- F1 menu: clicks and keys no longer lag or get lost in large windows (#3); the menu draws faster.
- Scoreboard: the Change Team prompt shows the arrow keys, or the controller's d-pad.
- Select A Hero and the campaign: the left / right arrows can be clicked.

## 0.1.4

This is the last update for a while.

- Galactic Conquest: mouse hover and clicks go only to the menu that takes input; Esc on the map opens the conquest menu, as Start does.
- Galactic Conquest: the Navigate and Purchase prompts show the arrow keys, or the controller's d-pad, instead of the PSP d-pad.
- Cheats tab: everyone / half / two become heroes, offer hero to both teams, turbo, launch everyone up, kill soldiers / tanks / flyers / turrets / vehicle riders, heal turrets, +10000 credits.
- Fixed: Endor could freeze with a hero (Cheat.MakeHero).

## 0.1.3

- Vehicles: getting in or out no longer needs a second press.
- Options: Vehicle sensitivity, for ship, tank, turret and walker aim.

## 0.1.2

- Galactic Conquest: the map moves on from Finance to Purchase (a recompiler bug skipped an instruction).
- Galactic Conquest: Enter / A close the popups after a battle instead of opening pause.
- Campaign mission select: hover a mission to select it, click the arrows to step; hovering an arrow no longer shows an empty mission.
- Controller: D-pad Left reloads on foot. An existing settings.ini keeps its old `weapon_action` pad bind; set it to `Left` under `[pad]`.

## 0.1.1

- Campaign tutorial: Enter continues popups, E takes weapons, and weapon swaps are noticed.
- Tutorial and hint prompts show the right PC keys (throttle, boost, grenades, block, autopilot, targeting and more).
- R reloads on foot (new default for `weapon_action`).
- Small walker: up/down aim is no longer inverted, and is faster.

## 0.1.0

First release.

- Native mouse and keyboard for menus, infantry, starfighters, tanks, turrets and walkers.
- Controllers (Xbox, DualSense, DualShock 4) with matching button prompts.
- Rebindable keys and pad buttons (F1 > Controls).
- Higher resolution, uncapped or capped frame rate, anisotropic filtering.
- Mods, texture dumping and a cheats tab.
- Only your .iso is needed: the disc is unpacked and its EBOOT decrypted on first start.
