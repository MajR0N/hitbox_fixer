# Hitbox Fixer ![C/C++ CI](https://github.com/MajR0N/hitbox_fixer/workflows/CMake/badge.svg)
This module fixes incorrect player server-side hitboxes in Counter-Strike 1.6, Half-Life and AG. (Create issue if want support for your mod).
This is a fork of [Garey27/hitbox_fixer](https://github.com/Garey27/hitbox_fixer) with extra fixes. All credit for the original plugin goes to **Garey27 (Gary)**.

## In simple words
In CS 1.6 the server has its own copy of every player's body, and it uses that copy to decide if a shot hit.
Sometimes this copy is wrong: it stands in a different pose, or in a different place, than the one you see on your screen.
Then you shoot at the head, you hear the hit sound, and nothing happens.

This plugin makes the server build each player's body the same way your game does, at the same moment you saw it.
So what you hit on your screen is what the server checks.

## Requirements
One of:
* HLDS version 8648 
* [REHLDS](https://github.com/dreamstalker/rehlds/releases) version 3.10 or above 
**This fork is developed and tested on a modified ReHLDS** (a ReHLDS build with three extra lag-compensation settings, see "Optional engine settings" below). It also runs on stock ReHLDS, but the timing fixes work best with the modified engine.

## Fixes
- [x] Fixes absolutely broken hitboxes when numblends == 1 (ducking/standing in reload weapon or plant c4 animation).
- [x] Hitbox backtrack based on client-side position.
- [x] Fixes broken hitbox position on spawn (since of correct backtrack)
- [x] Smooth changes between animations (landing, switching weapons) instead of an instant jump. The old pose is kept for 0.2 seconds, like in the client.
- [x] Players always stand upright on the server. A player can no longer tilt the hitboxes by sending a strange view angle.
- [x] A player cannot choose a longer "rewind time" than the server allows (limited to 0.1 seconds, like the engine does).
- [x] A new player no longer starts with legs turned the wrong way for the first moment.
- [x] Non-player entities (monsters, hostages) use the client-estimated frame (extrapolated from animtime) instead of the stale think-time frame.
- [x] The pose is taken at the moment your client saw it: the server reads the packet you acknowledged (not an average ping) and, with `hbf_unlag_pose 2`, shifts it back by each move's place in the packet.
- [x] Legs turn like the client's legs: the server replays the client's gait code (planted legs, catch-up speed, the turn at about 97 degrees, crouching and stopping after a strafe), using your own frame time.
- [x] Hitbox tuning knobs for what is left: a head / leg shift (`hbf_off_head`, `hbf_off_leg`) and a vertical shift.
- [x] Shots are logged with the evidence needed to debug them (`hbf_developer 1` and up).
## Downloads
* [Release builds](https://github.com/MajR0N/hitbox_fixer/releases)
## How to install
1. Download the zip from Releases and copy the `addons` folder into your game folder (for example `cstrike`).
2. Add one line to `addons/metamod/plugins.ini`:
   * Windows: `win32 addons/hitboxfixer/hitbox_fix_mm.dll`
   * Linux: `linux addons/hitboxfixer/hitbox_fix_mm_i386.so`
3. Restart the server or change the map. Done. You need [Metamod](https://github.com/theAsmodai/metamod-r) for this.

## Settings
Settings are in `addons/hitboxfixer/hbf.cfg`. You can also type them in the server console.

| Setting | What it does |
|---|---|
| `hbf_enabled 1` | `1` = plugin on, `0` = plugin off. |
| `hbf_developer 0` | Only for finding problems. `0` = off, `1` = prints short messages (animation changes, broken bones) and one line per bullet a human fires: `HIT` + hitgroup, or `MISS near pN` with how far the ray passed from that player's origin (side / up, in units) against the lag-compensated pose, `2` = also prints a status line for each player twice a second, `3` = also draws one thin line per hitbox (head red, the rest green) for the player nearest your crosshair (or the one in `hbf_developer_player`), constantly, to human players who have lag compensation on. They show the pose your client displays, so they should sit on the model even when it moves; a shot that counts outside them is a real desync. `4` = also two yellow edges of each true-size rotated box (the real hitbox outline). Use together with `hbf_developer_player`. |
| `hbf_unlag_pose 2` | Which moment the target's pose is taken from. `0` = the server's own pose history. `1` = the pose at the time the engine rewinds to (the packet you acknowledged). `2` = like `1`, and each move in the packet is shifted back by its own remaining time (use with the engine's `sv_unlag_permove`). |
| `hbf_gait_thresh 97.0805597` | The angle (degrees) between torso and legs at which a standing target's legs start turning to catch up. Tuned by hand on a live server; the odd digits matter, one step either way makes the legs look late or the hitbox early. |
| `hbf_gait_fast 3.5` / `hbf_gait_slow 0.05` | How fast the legs catch up (fast) and how slowly they move while the torso is within 5 degrees (slow). Same values as the client uses. |
| `hbf_gait_move 1` | After a moving target stops (for example after A-D strafing) the legs turn to the view. `0` = off. |
| `hbf_gait_duck 1` | A crouching target's legs follow the torso. `0` = off. |
| `hbf_gait_track 0` | Debug: force the legs to always follow the torso. Leave at `0`: the client keeps its legs planted for a while and this makes the hitbox differ. |
| `hbf_off_head "0 1 0"` | Shifts the head hitbox by "forward right up" units, measured in the body's frame. The default is what worked on the test server. |
| `hbf_off_leg "0 0 0"` | The same for both leg hitboxes. A shift fixes a constant displacement, not a leg pointing the wrong way. |
| `hbf_zoff_stand 0` / `hbf_zoff_duck 0` | Vertical shift of the whole pose (units), standing and crouching. A tuning aid. |
| `hbf_developer_player 0` | Print messages for one player only. Use the player number from the messages (`p3` = `3`). `0` = all players. |

## Tuning a hitbox
1. Stand a target still. Debug lines for a moving target lag behind it by up to 0.1 s, so judge only a stopped target.
2. Set `hbf_developer 3` (or `4` for more detail) and look at the target from the front and from the side.
3. Change `hbf_off_head "0 1 0"` one number at a time (forward, right, up) until the red head box sits on the head.
4. The shot log (`hbf_developer 1`) prints for each shot: HIT or MISS, how far a miss passed, the age of the packet you acknowledged, packet loss, and the target's animation. Send those lines with a bug report.

## Modified ReHLDS (recommended)
Everything in this fork is developed and tested on a modified ReHLDS build. The plugin also works with stock ReHLDS, but without these three switches the timing of the rewind is less exact (`hbf_unlag_pose 2` then only has the plugin half). The switches do not exist in stock ReHLDS, and the modified engine is not published yet.

| Setting | What it does |
|---|---|
| `sv_unlag_permove 1` | Each move in a packet is rewound by its own time, not once for the whole packet. Pair with `hbf_unlag_pose 2`. |
| `sv_hitbox_pad 1` | Widens a player's box by this many units in the first (cheap) test of a trace, so an arm or a raised gun that sticks out of the box can still be hit. |
| `sv_hitbox_grow 0.75` | Units added to each side of every hitbox in the exact test. `-1` = stock (0.5). |

## Known limits
* The client turns the legs itself and its code differs a little between client builds; a few percent of leg shots can still disagree. Use `hbf_off_leg` or bigger leg boxes in the models if that bothers you.
* Debug lines on a moving target lag behind the model; this is the drawing, not the hitbox.
* Weapon spread and recoil are separate from hitboxes and belong to ReGameDLL (see the companion AccuracyFix plugin).

## Credits
* **[Garey27](https://github.com/Garey27)** - author of the original Hitbox Fixer. The plugin and the idea are his; this fork builds on his work.
* This project is licensed under the GNU GPL v3 (see `LICENSE`), the same as the original.
