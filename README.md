# mpengine

A game-independent multiplayer engine in C++20: a dedicated server for up to 100 players on an
ordinary PC, a client core, and a benchmark that drives 100 headless clients over real UDP.
No game files, no GPU, no dependencies beyond a C++ compiler, CMake and Ninja (Linux).

## Build, test, run

    cmake -S . -B build -G Ninja && cmake --build build
    ./build/mp-tests
    ./build/mp-server --port 30120 --max-players 100 --password SECRET --key-file server.key
    ./build/mp-bot --password SECRET          # a test player that walks beside the first real one
    ./build/mp-bench --clients 100 --scenario crowd --rtt-ms 20 --jitter-ms 2 --loss 0.1 --duration 60

`mp-bench` starts its own server unless `--server IP:PORT` is given. `--scenario city` spreads the
players over 2 km; `crowd` puts all of them within 120 m. It exits non-zero when the load generator
itself could not keep up, so a slow generator cannot make the server look fast.
`--send always` turns off send-on-change for a comparison.
Stress options: `--burst-ms 200` (loss in bursts, not per packet), `--churn 30` (percent of the
players who leave and rejoin per minute), `--shooters 20` (percent who fire at the nearest player),
`--npcs 12` (street pedestrians every player's game shares), `--up-ms 10 --down-ms 60` (each way's
delay on its own; `--mirror` turns them round for every second player), `--script FILE.lua` (what a
game mode costs a tick), `--flood 50000` (packets a second of noise from a stranger). It prints p99.9 and, once a minute, its
memory, so a long `--duration` is a soak test.
The server listens on IPv4 and IPv6 unless `--bind` names one address; `--server` and `vicemp.ini`
take `IP:PORT`, `NAME:PORT` or `[IPv6]:PORT`.
`cmake -DMP_SANITIZE=ON` builds with ASan and UBSan.
`native/build.sh` cross-builds `vicemp.dll`, the game plugin, with clang-cl.

## Layout

| Path | What it is |
|---|---|
| `engine/messages.hpp`, `wire.hpp` | The protocol (version 14): explicit little-endian encoding, 20-byte motion records with optional details and descriptions, 1200-byte datagrams |
| `engine/server.cpp` | Sessions (cookie handshake, found by slot so an address may change), movement validation, client-owned street entities, 128 m spatial grid, per-viewer priorities, bandwidth budget, reliable lane for join/leave |
| `engine/udp.hpp` | IPv4/IPv6 socket; packets go in and out in batches (`recvmmsg`, `sendmmsg`) |
| `engine/client_core.cpp` | Handshake, clock sync, state sending, predicted replicas with smoothed corrections. The game adapter will sit on this class |
| `engine/crypto.cpp` | Packet encryption on Monocypher (vendored in `third_party/`): X25519 key exchange, XChaCha20-Poly1305, replay window |
| `engine/predictor.hpp` | Constant velocity, constant acceleration and constant-turn-rate prediction |
| `apps/` | `mp-server`, `mp-bench`, `mp-bot` |
| `native/` | `vicemp.dll`: our own native hook into the game (`hook.cpp`), the adapter on `ClientCore` (`plugin.cpp`) and what it decides without the game (`logic.hpp`, tested on Linux) |
| `tests/` | Wire, messages, predictor, decoder fuzzing, and a real server with clients over loopback |

## How it works

- Each client owns its own player and sends its state 60 times a second. The server refuses
  impossible movement and wrong tokens. Movement is a distance budget that fills at the speed
  limit (half a second of it at most); a move beyond it is a jump, allowed once every 2 s and
  shown to viewers as a jump. That bounds a speed cheat; it cannot tell a cheat's jump from fast travel.
- The server ticks at 60 Hz. For each client it sends the players within 400 m: every tick when
  closer than 60 m or closing fast, 30 Hz to 200 m, 10 Hz beyond. When a packet is full, what was
  left out has the highest priority next tick.
- Clients agree on server time (the lowest-RTT sample of the last 16), so every state has a sample
  time, and a replica is drawn where the player is now, not where it was.
  A replica is carried forward at most 250 ms plus the viewer's own round trip past its sample;
  the server paces its updates to each viewer's delay so that limit is not reached.

- Send on change: the server remembers what each viewer was last told about each player and
  predicts from it exactly as the viewer does. It sends again only when that prediction is off
  (3 cm plus 0.5 mm per metre of distance, 0.03 rad of heading, 0.3 m/s of velocity), twice per
  change in case one packet is lost, and at least twice a second.
- Encryption: every message after the key exchange is sealed. A server password, when set, is
  mixed into the session key, so a client without it never gets an answer. A client can pin the
  server's public key (`server_key` in `vicemp.ini`, the `server key` line `mp-server` prints with
  `--key-file`). Without a password or a pinned key the traffic is hidden from listeners but a
  machine in the middle could still pose as the server.
- Shots (lag compensation): the server keeps about a second of each player's accepted positions.
  A `Fire` message names the server time the shooter saw; the server rewinds the others to that
  time (300 ms at most), tests the ray against a standing capsule and sends a `Hit` event to the
  shooter and the victim. The plugin sends a `Fire` per round along the way the player faces and
  uses the damage in the server's Hit event. Nearby viewers draw the accepted shot as a tracer.
- Address changes: sealed client messages carry the player's slot in clear, so the server finds
  the session by slot and key. A packet that proves itself and is the newest seen moves the
  session to the address it came from (a NAT rebinding, Wi-Fi to mobile): no reconnect.
- Versions: a datagram of another protocol version is answered with 4 bytes naming the server's;
  the client reports it ("update the older of the two") instead of timing out in silence.
- Ids and generations: players are their slot; everything else has an id the server gave it (1024 and up), and its description says whose it is and at which of the owner's indices (0-39 street life, 40-62 what a mission made, 63 the car it left).
  Every record carries a 3-bit generation, so a late record of whoever held an id before is
  dropped. Nothing about a player is sent to a viewer before the viewer has acknowledged its
  introduction (name, generation).
- Descriptions: what a thing is (ped model, the car a player sits in, whose car, which seat)
  travels with its first record, on every change and every 2 s.
- The street: a client can list up to 40 street pedestrians and vehicles its game owns (`Entities`,
  ten times a second). They are replicated like players, at a lower rate. Of players within
  80 m of each other only the lowest slot is the *authority* whose list is heard; the server
  tells each client which it is. In the game the authority shares the things nearest to it
  and the others hold their own population at zero and draw the authority's.
- In the game (`native/plugin.cpp`): remote peds walk on a walk task aimed ahead (the only way
  this build animates legs) while being placed each frame; a player in a car is shown in a car
  of that model, passengers in the driver's car; each of these has a switch in `vicemp.ini`.
  Headings are radians from +Y, anticlockwise.

## Not built yet

Player accounts beyond a key per name, reading a game's own mission script (the plugin can only
see that a mission seems to run, see protocol 9 below), handing street pedestrians and traffic to
another player when their owner leaves, wanted level, props and markers for scripts, hole
punching or a relay for players behind a NAT the router will not open, a Windows build of the
server. The server is one thread: at 100 players a tick takes about 4 ms of its 16.7 ms.

Everything in `native/` compiles and is unit-tested where it can be (`model_key`), but none of
it has been run in the game yet.

## Added 2026-12-11 (protocol 4)

- **Address changes are checked.** A session moves to a new address only after that address answers a sealed `PathCheck` (test: `test_address_takeover`).
- **Router port forwarding.** `mp-server --open-port` asks the router (NAT-PMP, then UPnP) to forward the UDP port while the server runs and prints the address friends use. `--check-router` only looks. Tested against a pretend router (`test_portmap`), not a real one.
- **Plugin (untested in game):** removes this game's own street life while another game is the street authority (`clear_street=0` switches it off); a car a player leaves stays parked; passengers sit in the seat they report; a thread keeps the session alive while the game runs no frames; a goodbye is sent when the game closes cleanly.

## Added 2026-12-12 (protocol 5)

Server, bots and plugin must all be protocol 5.

- **Bigger shared street.** One player's game shares up to 63 street pedestrians and vehicles (was 24); the list goes out in as many datagrams as it needs. `--max-street N` lowers it and the clients are told. Measured on a busy machine: 100 players sharing 12 each, tick p99 7.0 ms; sharing 40 each (3360 at once), tick p99 13 ms, over the 8 ms target, so use about 24 on a full 100-player server.
- **Parked cars for late arrivals.** The car a player left is index `kParkedK` of what it owns: heard from every player, authority or not, and from anywhere. Whoever arrives later sees it; whoever drives off in it says whose it was and it becomes theirs.
- **Health is the server's.** 100 at the start, `--hit-damage` (20) per hit, slow mending when unhurt. At 0 the player is dead for everyone (`kFlagDead` on its record), cannot shoot, and is back after `--respawn-ms` once its own game shows it alive. A death in a player's own game counts too. A changed client can still refuse to fall over on its own screen; for everyone else it is dead.
- **Console.** Type at the server's terminal: `players`, `kick WHO`, `ban WHO-or-ADDRESS`, `unban ADDRESS`, `bans`, `say TEXT`, `tell WHO TEXT`, `health WHO N`, `vars`, `set KEY VALUE`, `save`, `quit`. A kicked address is not let back in for a minute; bans are by address and kept in `--ban-file`.
- **Saved world.** `--world FILE` keeps each name's last place, health and time played, the world's variables and scripts' data: saved every minute when changed, on `save`, and when the server stops. Names are not accounts: anyone can use a name.
- **Lua scripts.** `--script FILE.lua` (Lua 5.4.7, vendored, MIT). Events and functions are listed in `engine/script.hpp`; `scripts/example.lua` greets, keeps score and adds two console commands. Scripts cannot reach files or processes; one that never returns is stopped.
- **Time and weather follow the host.** World variables (`time`, `weather`, anything a script sets) are told reliably to every client and to whoever joins. The lowest slot is the host: its plugin says its game's clock and weather every 10 s, the others set theirs. This is all of "story sync" there is: missions, cutscenes and mission state are not synchronized. The host's mission actors near it are shared like any street life, so a guest sees them, but the guest's game does not run the mission.
- **A forwarding never outlives the server.** `--open-port` starts a small watcher process that removes the forwarding if the server dies without cleaning up, and records it in `~/.local/state/mp-server/` so the next start (or `--close-port`) removes what a power cut left.
- **Plugin (untested in game):** all of the above on the game's side: `world=1`, `restore_position=0` in `vicemp.ini`; a dead player's puppet is killed and replaced when it is back; kicked or banned, the plugin waits 65 s or 10 minutes before trying again.

## Added 2026-12-12 (protocol 6): one player's mission for everyone

What RAGECOOP-V does for story co-op was read first (MIT, C#): it has no mission sync either.
It keeps mission-made peds and vehicles out of its traffic clean-up, shares them like any
other entity, fires real bullets in every game and sends a kill event. That is the model here:
one game runs the mission, the others are in it.

- **Mission actors from any player.** Indices `kMissionK0` (40) to 62 of what a player owns are for what a script of its game made. The server hears them from every player, not only the street's authority (`mission_entities`, on by default); viewers never hide them behind their own street. Street life now has indices 0 to 39 (`--max-street` up to 40).
- **Damage and kills on shared peds.** A viewer's copy of another game's ped can be hurt. What it loses is sent as a running total (`Harm`, five copies over half a second, so a lost or repeated one changes nothing); the server checks range and passes only what is new to the owner (`RelKind::Harm`), whose game takes it off the real ped. Lua sees `harm(attacker, owner, amount)` (-1: killed) and can refuse it.
- **Dead is dead everywhere.** A ped that dies stays listed with `kFlagDead` for ten seconds; the others see it fall instead of vanish.
- **Real drivers.** A shared car carries its real driver's model, not a stand-in.
- **Following a mission.** When a mission moves the player whose game runs it, that game says where (`ev.warp`); a player in the same world who was within 60 m of it in the last five seconds is taken along (`follow_host`). Since protocol 20 that is the mission's player, not the session's host.
- **`hold_missions`** (off): while another's mission runs in a player's world, that player's game is told a mission is running, so its own story starts none. The native is inferred and has never been seen working in this build.

Tests: `test_missions` (465 checks in all, with the review fixes below). None of the plugin side has run in the game.


### Review fixes, same day

An independent read of the code found these; each is fixed and, where a test can reach it, tested.

- **Handshake cookie** was an invertible mix: one Hello gave away the secret, and with it Connects from spoofed addresses. Now a keyed BLAKE2b tag.
- **Memory growth**: grid cells were never freed (a parked car moved cell by cell filled the map); an index re-made in a loop flooded the tomb list. Empty cells are let go; an index is made anew at most four times a second.
- **Lua**: a script that caught the "ran too long" error could loop on; a pattern match could run for hours inside one library call. The error now fires again at once; pattern steps are counted (`lstrlib.c` is patched, two lines).
- **World variables**: a host's `SetVar` is limited to five a second and cannot fill the table (clients may create keys only while fewer than 32 exist). A client that never acks is dropped instead of silently losing events.
- **Passwords**: 200 wrong passwords a second no longer lock out addresses that had none.
- **Saved world**: long script values were cut on reload; health was saved but never applied, so leaving and coming back healed and revived.
- **Parked car taken by someone far from its owner**: the server now takes it off the owner's list itself.
- **Console**: `kick 4294967295` read outside the player table.
- **NAT-PMP**: a late duplicate answer was read as a refusal.
- **Plugin**: `give()` could release a turn it did not hold, and a frame longer than 2 s lost its turn to the keep-alive thread (now 10 s); a driver made after its car was replaced stood in the road.

Left as it is: an unwritable port-forward record is not reported (`portmap.cpp`).


## Added 2026-12-12 (protocol 7)

Build the server, bots and plugin from this tree.

- **Shots.** Viewers within 120 m of the shooter see a short tracer from its puppet, whether the shot hit or missed. It is drawn on the overlay and cannot hurt anyone. The server sends the damage it actually scored, including zero in practice mode. The plugin also shows the latest projectile the game can identify for each nearby shooter as a moving marker. Projectile samples never score hits. Throws that the game's projectile lookup does not report are omitted.
- **Ped details.** Aiming, direction, ragdoll and weapon-drawn state travel in packed fields for players and shared peds. A change gets two more copies and an occasional refresh in case they all went missing. The local player uses camera aim once the plugin can identify its rotation units; shared peds use their forward direction. The plugin uses a ragdoll task on invincible puppets and draws indicators for damageable shared peds, aim and weapons in hand. This build's cover queries are stubs, so only the protocol carries the cover bit.
- **Vehicle details.** Driven, shared and parked cars carry engine, low beams, siren, horn and open-door state. Body health, broken doors and recognized paint-shop items travel with `kFlagMeta`. Stock and custom colours that the paint slots do not expose are omitted. Applying paint-shop items outside the shop still needs an in-game check.
- **Chat.** Press **T** to type, **Enter** to send and **Esc** to cancel. Lines are limited to 98 UTF-8 bytes, one per player per second and eight per second across the server. Lua can refuse a line with `on("chat", function(player, text) return false end)`. Player names are supplied by the server. Console `say` and script messages use the same display. The overlay polls the keyboard while the game is focused, so the game can also see those keys.
- **Name tags.** The plugin projects other players' names within 30 m and checks line of sight when the native is bound. The Windows overlay, native calls, and projectile reporting still need in-game testing under larp/Wine.

Set `visible_shots`, `ped_states`, `vehicle_details`, `chat`, or `name_tags` to `0` in `vicemp.ini` to turn off that feature. All five default on.

## Added 2026-12-12 (protocol 8): the backlog's gaps

Server, bots and plugin must be from this build. Release and ASan + UBSan: 608 checks, 0 failed. `vicemp.dll` cross-builds without warnings. Nothing in the plugin has run in the game yet.

- **Slow ticks after a join: fixed.** A client used to drop every reliable message that came before its turn, so after a join the server resent 16 messages to every client every 100 ms for seconds, and those ticks took 10 to 15 ms. The client now keeps up to 32 early ones and applies them in order. 100 players, 12 street things each: tick p99 4.5 ms (was 13.4), p50 3.2 ms.
- **Cheaper replication.** Each viewer's entity records are in a flat table instead of a node map, the grid carries positions so out-of-range things cost one read, and street life is looked at on every third tick (it is sent 20 times a second at most).
- **One outbound budget per player.** Reliable messages go first with at most half a tick's budget, the snapshot gets what is left, tracers are shed first (`shed_shots`).
- **Shots and walls.** `Fire` carries how far the bullet went in the shooter's own game before the world stopped it (the plugin halves the line of sight along the ray nine times); the server ends the ray there plus one metre. The server has no map, so this stops honest clients shooting through walls; a modified client can still claim a clear line. (Since protocol 15 a ray does it, and others are asked: see there.)
- **Hit shapes by posture.** Standing, behind cover (lower half), on the ground (low and wide), in a seat (what shows above the door).
- **Chat is answered.** Every `Chat` gets a reliable `ChatResult` (sent, too fast, refused by a script); the client retries for two seconds until it comes and the plugin shows why a line was not sent. An ack of a reliable message that was never sent is a violation.
- **Saved places belong to a key.** A client may have its own Ed25519 key (`vicemp.id` beside the DLL, made on the first run; `mp-bot --identity HEX`). It signs the handshake; the world file keeps the key with the name, and the same name without that key is refused (`name_taken`). Names saved before this have no key until one is used with them.
- **Benchmark.** `--busy` adds changing aim and car switches, horns, thrown things and chat lines. Exit code 3: the load generator fell behind; 4: a target was missed. The run prints where a tick's time goes.

Open at that point (most of it closed by protocol 9 below): testing in the game; server-issued entity ids (ids are still owner slot + index with a 3-bit generation); server-kept NPC health (damage is still passed to the owner's game); mission objectives; real projectiles; more ped and vehicle state; separate reliable lanes; props and markers for scripts.

## Added 2026-12-12 (protocol 9): ids, health, missions, projectiles, lanes

Server, bots and plugin must be from this build. Release and ASan + UBSan: 671 checks, 0 failed.
`vicemp.dll` cross-builds without warnings. 100 players with 12 street things each: tick p99
4.2 ms (4.5 ms with `--busy`), both runs valid. Nothing in the plugin has run in the game yet.

- **Ids come from the server.** A player is still its slot. Everything else gets an id from the
  server (1024 and up, handed out in turn), and the id says nothing of its owner: the
  description carries the owner and the owner's index. A car keeps one id for as long as it
  exists: driven (`car` in its driver's description), left standing (its owner's parked entry
  takes the id over), driven off by someone else (the state says `car = id` from its wheel,
  within 30 m, same model; nobody is told it went and came), and after its owner has left the
  server (the server keeps it where it stands for `--car-minutes`, 10 by default, 64 at most).
  A passenger says the id of the car it sits in.
- **A shared ped's health is the server's count.** Its owner's game says it (and may only say
  it is lower); what the other games take comes off it; at 0 it is dead for everyone at once.
  Every viewer is told the count, a late one too, and the owner's game is told what is left.
- **The session's mission.** One at a time, kept by the server and told to everyone, late
  joiners included: state (running, passed, failed, over), part, goal, whether a cutscene
  plays, whose game runs it. Whoever started it is the only one heard until it ends; its owner
  leaving fails it. Scripts have `mission_start`, `mission_stage`, `mission_end`, `mission()`
  and a `mission` event (`scripts/mission_example.lua`); the console has `mission [pass|fail|clear]`.
- **Projectiles have a life.** Each thrown or launched thing has its shooter's number, says
  where it is and how fast, and ends once (ended, or blew up). Ends are relayed before
  tracers. `Fire` carries the weapon.
- **Three reliable lanes**: session (join, leave, variables, mission), combat (hit, harm) and
  chat, each with its own numbering, acknowledgment and resend. Chat waits when a tick has
  used a quarter of the player's budget, and a chat burst cannot hold up a hit.
- **Explosions are scored.** A thing that was seen flying and blows up near where it last was
  takes the other players' health by distance: `--blast-damage` (60) at its middle, nothing at
  `--blast-radius` (6 m), two a second per player at most. The server has no map, so a wall
  does not shield; what it does to its thrower is the thrower's own game's to say.
- **More state.** Peds: jumping, climbing, falling, swimming, reloading, parachute, the weapon
  in hand. Vehicles: nose up and lean, burst tyres, missing windows.

In the plugin (all unverified in the game; each new native is used only if the game has it):

| Feature | Switch in `vicemp.ini` | Natives it leans on |
|---|---|---|
| Cars by id (handover with no second car) | `vehicles` | none new |
| Ped health from the server | `npc_damage` | none new |
| Mission state told and shown | `mission_state` | `_IS_CUTSCENE_PLAYING` |
| Real bullets of the shooter's weapon, no damage | `real_bullets` | `SHOOT_SINGLE_BULLET_BETWEEN_COORDS` |
| Explosions where things blew up, no damage | `explosions` | `ADD_EXPLOSION` |
| Jump and climb on remote players | `ped_tasks` | `TASK_JUMP`, `TASK_CLIMB` |
| Posture bits and labels | `ped_states` | `IS_PED_JUMPING/CLIMBING/FALLING/SWIMMING/RELOADING`, `GET_PED_PARACHUTE_STATE`, cover queries |
| Tilt, tyres, windows | `vehicle_details` | `GET/SET_ENTITY_ROTATION`, tyre and window natives |
| Controls off while typing, cursor, scrollback, own key | `chat_focus`, `chat_key` | `SET_PLAYER_CONTROL` |
| Name over the head | `name_tags` | `GET_PED_BONE_COORDS`, else `GET_MODEL_DIMENSIONS`, else 1.2 m |

What this does not do:

- **The plugin cannot read the game's mission script.** No native for it is known in this
  build. It says "a mission runs" when script-made things are about or a cutscene plays, counts
  ended cutscenes as parts, and says failed only if the player died near the end; it cannot say
  passed, and it has no name or objective text. A server script can do all of that.
- **A guest's game still does not run the host's mission**: it sees the actors, their health
  and the mission's state.
- A thing that vanishes within 20 s of being thrown is told as blown up; the explosion's type
  is not known (the others show type 2).
- Street pedestrians and traffic still go when their owner leaves; only cars are kept.


## Added 2026-12-12 (protocol 10): loading, worlds, marks, whose harm, and what RAGECOOP does better

Server, bot and plugin must all be from this build. Engine side tested (736 checks, release and ASan); the plugin side builds warning-free and has not run in the game.

**Engine**
- **Away (loading screens).** A client says its game is not running (`kFlagAway`). The server stops treating it as street authority, keeps its mission things and parked car for `away_hold_s` (120 s), pins it where it was, refuses its shots, throws, harm and uses, and does not let it be hit (once per minute at most, and not if it was hit in the 5 s before). Viewers get `kPedAway`.
- **Worlds.** Every player is in one of 256 server-assigned worlds (`world WHO N` on the console, `set_world(id, n)` in Lua). Replication, shots, blasts, harm, car claims and street authority stay inside a world; chat, the mission and variables do not.
- **Signals.** A variable whose name starts with `ev.` is told once to who is connected, kept 10 s, never saved and never replayed. The host's mission jump is now `ev.warp` and carries the mission's serial, so an old one cannot move anybody.
- **Marks.** Scripts place up to 64 marks (`mark_set`, kinds point / area / use, optionally for one player). Entering an area fires `reach(player, mark)`; pressing the use key inside a use mark fires `use(player, mark)`.
- **Things a script places.** `thing_create("vehicle"|"ped", model, x, y, z [, heading [, world]])`, up to 128. A vehicle can be driven off like any parked car; a ped stands and cannot be hurt.
- **Whose harm is heard.** Harm to a shared ped needs a cause the server saw the reporter do: an accepted shot, its own thrown thing going off near the ped, being at a wheel within 15 m, or being within 5 m. Anything else is refused and not owed later.
- **World file.** Version 2 ends with `end N`. A cut file is copied to `PATH.cut` and what is whole is loaded; a foreign or unreadable file stops the server from starting. Saves are fsynced, and autosave runs every `autosave_s` while anyone is connected.
- **Also:** a Lua `join` handler returning false turns the player away; `Detail.move` carries gait and getting in/out; grid cells and view maps no longer allocate in the steady tick.

**Plugin** (each behind a switch in `vicemp.ini`, all on: `away_state`, `marks`, `smooth_vehicles`, `smooth_peds`, `gait`, `quiet_street`, `time_scale`, `harden_puppets`, `check_models`, plus `frame_budget_ms=4` and `use_key`)
- Says "away" while the game has no player ped or reports a loading screen or character switch (believed only once it has also reported "not loading", after 0.5 s, and never from a game that flips).
- From RAGECOOP: moving puppets are steered by velocity and left to the game's physics, snapped only when far off (capped push, leaky-bucket snap); gait comes from the owner's game; parked cars, ambient peds, trains, boats and cops are held back on a street that is another's; time scale is forced to 1; puppets do not flee.
- Spawns: nearest first and players before street life; a spawn that stalls is set aside (at most 8) and reaped if it finishes; models this game does not have are not asked for.
- Frame budget: the plugin times its part of each frame and shows street life less far when it is over `frame_budget_ms`.
- Marks are drawn by the overlay with their distance.

**Review (independent read of the diff), fixed:** the away shield could be renewed and the player could move while away; coming back from away dropped the held things; an away state wiped the player's car details; signals could fill every client's variable table; a world change duplicated the parked car; rocket harm was reported as a bullet and refused; the steering push was unbounded; an unreliable loading native could flap; Lua ids above 2^32 wrapped; a cut last line in the world file was parsed.
**Not fixed then, fixed in the second review below:** a lost Fire packet made the harm of that one shot refused; the autosave's fsync ran on the tick thread.

**RAGECOOP has, we still lack:** taking over death and respawn; real aiming tasks and ragdoll bone sync; clothes, weapon components, more vehicle appearance; server-to-client custom events, native calls and file download; exact weather blending; objects and map blips (this build has no known object-creation native; marks are drawn by our overlay instead).

**Still not possible here:** checking shots against the map on the server (it has no map); reading the game's own mission script; running the host's mission in a guest's game.

Benchmark, 100 players, 20 ms RTT (busy machine, generator marked the run invalid): tick p50 3.3 ms, p99 4.6 ms.

## Added 2026-12-12 (second review, still protocol 10)

**Fixed, engine**
- A shot is sent twice, 20 ms apart; the server takes the first copy it sees and drops the other (it remembers the last four shots it took). One lost packet no longer loses a shot or the harm it did.
- The world is written by a thread of its own. An admin's `save` and the server stopping still wait for the disk.
- A script that removes things or moves a player between worlds from inside an event (a mission ending, a player leaving) no longer makes that tick read a record that is gone.
- A game that reports itself loading is not measured for movement; when it is back it may be anywhere, once.
- A thrown thing must first be heard of within 30 m of its thrower, and may only blow up where it could have flown to since it was last seen. A client can no longer place an explosion on a player 150 m away.
- A name in use is its user's: a second player with another key is turned away, and a saved name's key is never replaced.
- States have a packet budget of their own (250 a second), so a burst of harm reports cannot freeze a player for the others.
- Whoever takes a mission owner's place after it left is not the mission's owner.
- Scripts: one instruction budget for a handler and everything it sets off; mark and thing world numbers are range-checked.

**Fixed, plugin**
- A street car whose wheel we took is not pulled along its old road and not deleted from under us.
- Trains, boats and police are switched back on when the session ends.
- The frame budget measures the plugin's work, not the cost of drawing the overlay.
- A puppet car whose driver the game took away gets a new one.
- The tick hook's own entry is set before the hook is enabled; after 300 faulted frames the plugin switches itself off and says so.

**Found, not fixed**
- Taking the wheel of another game's street car does not hand the car over: the owner's game still drives its copy, so the others see two cars. (RAGECOOP hands ownership over.) Needs a server transfer like the one for parked cars.
- Models asked for are never released: no release native is known for this build.
- A wrecked or burning car is not shown wrecked in the other games.
- Cars carry heading and tilt, not full rotation and spin: rolls and bikes look stiff. Getting in and out is a warp, not an animation.
- The session's host can overwrite any world variable unless a script refuses it in `on("var")`.
- The overlay window is made on the game's script thread; a host name (not an address) for the server is resolved on the first frame.
- No voice chat.

Benchmark, 100 players, 20 ms RTT (busy machine, generator marked the run invalid): tick p50 3.3 ms, p99 4.9 ms.

## First runs in the game, 2026-12-12 (protocol 10)

The plugin loads, hooks the tick, connects, reports the game's mission and cutscenes, and shares street life (13 things) as street authority. Not yet seen in the game: another player's puppet, a second game.

- Run 1: the game froze at the first text drawn. The overlay window was shown from the game's script thread. The window now has a thread of its own.
- Run 2: the parachute-state native faulted and the game died a second later. It is not asked any more, and any native that faults once is never called again.
- Run 3: 90 seconds, no faults; our part of a frame 1 to 3 ms.
- The mission detector starts and ends a "mission" every few seconds outside cutscenes: to be looked at.
- `mp-bot --at X Y Z` makes a bot wait at a place (a bot at the origin is never told of a player far away, so it never followed).


## Third review, 2026-12-12 (still protocol 10): client, scripts, tools

- **Scripts really stop.** The instruction count was reset by every nested event (a handler that starts a mission or sets a health set off another handler), so a loop doing that ran for ever. The count and a clock now belong to the outermost handler: 30 million instructions or 50 ms (500 ms for a script's first run), whichever comes first. The clock is also checked by the allocator, so work inside one library call (`upper` on a 100 MB string) is stopped too.
- **A mission's end is heard.** It was sent three times and then never again; now it is said every second for as long as the server still has our mission running.
- **A full send buffer loses one packet, not the batch.** `flush()` used to give up on the rest of up to 64 queued datagrams.
- **What the server says is checked by the client.** Text, player and mission names, mark labels: printable UTF-8 only; a spawn place outside the world is ignored. Mark positions are read the same in every locale (a game with a decimal comma lost them). Time differences never underflow when two threads take turns. `wrap_angle` returns 0 for inf/NaN and copes with huge angles (it looped for ever).
- **Port forwarding.** Only the gateway's SSDP answer is believed, and its description must be on the gateway (any machine on the network could answer and name a false outside address). The NAT-PMP lease the router grants is read and renewed at half of it; a failed renewal is logged and retried in a minute. An HTTP exchange with the router has an overall deadline. The forwarding record is only kept in a private directory under `$HOME`/`$XDG_STATE_HOME`; without one, `--open-port` is refused.
- **mp-server.** Numeric arguments are range-checked (`--port 70000` was port 4464); the banner shows the player and tick limits the server really uses. A server started in the background no longer stops (SIGTTIN) when someone types; it reads the console only while it has the terminal.
- **mp-bot** checks `--name`, `--identity` and `--at` before connecting and says what a Reject can mean (full, name taken, or a name kept for another key).
- **mp-bench** no longer passes on nothing: 2 clients at least, 200 samples per kind of player the scenario has, and a coverage target (99% of in-range viewer/player looks drawn fresh; stale and missing ones are counted, not left out). Skipped steps after a stall count as late. Measured ticks are taken from the end of the run, and more than 1% of them over their period fails the tick target. Street looks over 30 m off are counted and printed.

## Added 2026-12-12 (protocol 11): car hand-over, host variables, car state

Server, bots and plugin must all be protocol 11.

- **Carjacking keeps one car.** A player at the wheel (seat 0) whose state names a street car it is shown (`meta.car` = that replica's id) takes it, if it is of that model, within 10 m and not wrecked. The car goes on as that player's car under the same id. The game that listed it gets a `Given` event (`RelKind::Given`: its index, generation, the id and the new holder's slot); that entry is not heard again while that game goes on listing it. A player who gets into a car of its own street keeps the id the others know, with no event. `ClientCore::set_given_hook` and `set_car_hook` (the id the server gave our car) are the plugin's side.
- **The host sets only its own variables.** From a game: `time` (HH:MM or HH:MM:SS), `weather` (up to 8 hex digits), `ev.warp` (`x y z n slot serial`, its own slot only), and names starting `host.`. Everything else is the scripts' and the admin's. Refusals are counted in `vars_refused`.
- **Harm is told once per tick.** All reports against one ped in a tick reach its owner as one `Harm` event with the summed amount (`harm_merged` counts the folded ones).
- **Saves hand over changes only.** The saver keeps its own copy of the world, seeded at start. A save gives it the players, variables and store keys that changed since the last one, plus where the players still here are. The tick no longer copies the whole world; `save_tick_us` is what the last hand-over cost.
- **Car state.** `Detail` has `kCarWrecked`, `kCarBurning` (in `known`/`on`) and `kCarSteer` with a `steer` byte (front wheels, degrees, -90..90). They travel for players' cars and street cars like the other switches.

### Networking additions (still protocol 11)

- **Extrapolation per replica.** A replica whose motion proved hard to foresee (recent prediction error, hard turns, hard acceleration) is carried forward for less time, down to 50 ms, and for the connection's whole horizon again once it moves steadily (`ClientConfig::adaptive_horizon`; `mp-bench --fixed-horizon` compares).
- **Interest looks ahead.** Something beyond the radius that closes in is shown early, by how far it closes in `interest_lookahead_s` (1.5 s; at most a quarter of the radius). What is shown stays shown to 1.2 times the radius, so nothing flickers at the edge.
- **Hand-overs have an order.** Street records sampled before an index changed hands are not heard (`stale_owner`), and a car that just changed hands stays with its new driver for 1.5 s. A refused claim is repeated without making up car ids.
- **Deadlines.** Hit markers that waited over a second are not sent (`expired_events`) or not shown (`late_hits`). The damage they tell the victim of is always delivered.
- **Benchmark.** `mp-bench` prints corrections over 0.5 m, looks past a replica's horizon, clock error and, with `--carjack`, how long a car hand-over takes.
- **Lost health is a sum, not an event.** Every snapshot says how much others took of this player's health in this life (`SnapshotHeader::hurt`); the client takes what is new of it. Hit events are markers only, so a full queue or a lost packet costs no damage and nothing is taken twice.
- **Acks** count only up to the newest event that went out on a lane, not the newest one queued.
- **Every street index** remembers that its car went to another player (it was the last eight).
- **One passenger to a seat.** Who was heard in it first keeps it; another one who says the same seat is shown in the next free one (`seats_contested`).
- **A mission's jump (`ev.warp`)** goes to the players in that world only, and is dropped when the player who said it leaves. (Until protocol 19 only the session's host could say one.)

## Added 2026-12-13 (protocol 12): shutdown recovery, readiness, replay bot, traces

Server, bots and plugin must all be protocol 12.

- **A fault gives the game back.** When a native the plugin cannot do without faults, the clean-up used to go through the same blocked path, so it did nothing: typing in chat at that moment left the player without controls. The clean-up now has natives again, all but the one that failed, and each step (controls first, then weather, mission flag and trains, then the other players) is guarded by itself. A ped still being made when it went off is removed when it arrives. `native/selftest.sh` runs the plugin's real code under Wine against a pretend game whose natives really fault, with the chat open.
- **Readiness** (`Msg::Ready`). A client says its game build, what its player has switched on, what its game has the natives for, what was lost to faults, and what has been seen to work. The server logs the first report, every loss and a plugin that switches itself off; `ready [WHO]` on the console shows it all. The plugin logs the same line.
- **Replay bot.** `mp-bot --replay NAME [--delay 3] [--take-cars] [--trace FILE.csv]` does what one player did, some seconds later: walks, drives, rides along, gets out and leaves its car, which that player can take. With `--take-cars` it also takes cars others left. It does not shoot or chat. (`engine/replay.hpp`, `engine/track.hpp`)
- **Traces.** `trace=1` in `vicemp.ini` writes `vicemp-trace.csv`: where each player and thing near you should be, where it is, its car and seat, and why it is not there yet, on the server's clock. The log's status line has the average and the worst distance either way.
- **`tools/bundle_logs.py`** packs logs into one local file without passwords, keys, addresses, e-mail addresses or home folders. Names and chat stay in.

Not done: walls. The server has no map, so it believes the shooter's game about what stopped a bullet, and a wall does not shield from a blast. That needs the game's collision geometry on the server. (Done another way in protocol 15.)

## Added 2026-12-13 (protocol 13): endings that are answered, world changes, saves

Server, bots and plugin must all be protocol 13. An older build is told to update, not let in.

**Server and client**
- **How a thrown thing ended is answered.** The client says it until the server has answered (two seconds at most), and the others hear it on the reliable combat lane. Three ends: it blew up, it went without blowing up, or the game cannot tell (`ShotKind::Lost`). Only the first one hurts anybody.
- **Use keys are answered** (`Msg::Answer`): done, gone, too far, too soon, not now, refused. One press at a time; a repeat of the same press is answered from memory and never runs the script twice.
- **Moving to another world is a step both sides take.** Every move has a number; what a client sent from the world before is dropped, and its clock, marks and cars are the new world's from the first snapshot. Scripts hear `arrive(player, world)` when the player is really there.
- **Seats.** A passenger is told the seat it was given, or that the car is full, instead of sitting on somebody in its own game.
- **The host stays the host** until it leaves or its game has not run for `--host-grace` seconds (20). Then the player who has been here longest takes over, one with a game before one without.
- **A refused player is told why** (full, name in use, name kept, too many from one address, or a script's own words: `return false, "text"` from `join`), and nobody hears of a player who was never let in.
- **Scripts have a share of the tick.** Events wait in a queue and run after the tick's packets are out, for `--script-ms` (4) at most; one handler is stopped after 20 ms. `scripts` on the console lists what each event costs.
- **Noise costs little.** Packets over 800 a second for one player, or 200 a second from one unknown address, are dropped before any decryption, and a read never takes more than 4 ms of a tick.
- **A car outlives a paused or leaving passenger or driver** where it stood, with its looks; a paused player keeps its seat.
- **Marks** know which setting of a number a key press meant, count a player who runs through one between two packets, and do not count a jump as walking.
- **Chat** says how many players a line did not reach because their queue was full.

**Saves**: world format 3. Each player's record has its world, and with `world_keep(n)` a script makes players who leave in world `n` come back to it; from other worlds they come back to where they last were in world 0. A version 2 or damaged file is copied aside (`.v2`, `.cut`) before anything is written, and the server does not start if that copy cannot be made, or if the file is from a newer version.

**Plugin** (run against a pretend game under Wine, not in the real one)
- A grenade that is gone has not necessarily gone off: the game is asked whether something explodes there (`IS_EXPLOSION_IN_SPHERE`) for 0.2 s. If this build cannot answer, the others are told "not known".
- A tyre, window, door or dent that is whole again in its own game, or a health that rose, repairs the car here, and then all that is still broken is broken again.
- What others did to our street peds and cars is kept by index, not in a list of 256: nothing is lost in a loading screen, and a kill stays a kill.
- The seat the server gives is taken (`SET_PED_INTO_VEHICLE`), or the car is left when it is full.
- **Speed of the game.** It is held at 1 while connected and given back afterwards. No native reads the speed, so the plugin hooks `SET_TIME_SCALE` and remembers what the game's scripts last asked for. Two limits: a slow motion that began before the plugin was loaded, or that the game's own code sets without that native, is not known, and the speed is then given back as normal.

Tests: 21,287 checks, release and ASan + UBSan, 0 failed. Benchmark, 100 players in a crowd on a busy
machine (the generator marked the runs invalid): tick p99 7.0 ms with street life and shooters; 8.1 ms
with 50,000 packets a second of noise on top, which nobody's position error shows.

**Unequal delays.** A client works out the server's clock as if both ways took the same time, so it is off
by half their difference. With 10 ms up and 60 ms down for everybody the clocks are 25 ms off, all the
same way, and nothing is seen of it. With every second player the other way round it adds up: cars are
drawn 124 cm off (p95) instead of 12. Shots still hit what they were aimed at (960 of 960), since
the server goes back to what the shooter saw. No exchange of packets between two machines can measure
that difference, so this is a limit, not a bug.

Two real games have never been connected to each other yet.

## Added 2026-12-13 (protocol 14): a review's findings

Server, bots and plugin must all be protocol 14. Each of the first four has a test that fails on the code before it.

- **A death is seen before it is over.** With a short `--respawn-ms` the next life could begin before the player had heard of the death, and the last of its lost health went with the old life. A client now says which death it knows of, and is brought back only after that and after its own game has died and recovered (a client without a game: after a quarter of a second). A game that is loading is waited for.
- **The host's jump stays in its world.** What a game signals (`ev.`) says whose it is and of which world; a client that has moved on, or that has heard that player leave, does not act on it, however late it comes.
- **Seats are the car's.** A passenger's game says how many the car has, and the server gives out none past that. Who is too many is told so and stands; a viewer's game no longer puts them in the last seat, on top of whoever has it.
- **Harm waits for room.** When the owner's combat queue is full, what was done to its peds is kept and added up until there is room, so a mission never goes on with a ped that is dead for everyone else.
- **Getting into a car is shown from the first step**: the player says which car and which seat it is going for, also one of its own street, and the others' games walk it there.
- **Engine health** travels beside the body's, through hand-overs too, and a rise counts as a repair. This game's unit for it is not known (0 to 1, or 0 to 1000), so the plugin reads it off whole cars first and neither says nor sets anything until it knows. (Seen in the game since: it is 0 to 1.)
- **`mp-bench --carjack` has to prove something**: 20 tries at least, 99% given, 95% of them within 250 ms and a round trip. Two players who reach for one car are counted apart: one of them gets it.

## Added 2026-12-13 (protocol 15): the first runs in the real game, and walls

Server, bots and plugin must all be protocol 15.

The plugin ran in the game with a replay bot as the other player. No native faulted and none was missing. What no test outside the game could have shown:

- **Nobody could see anybody.** This game does not draw what it makes until a script shows it. The plugin now does, and looks once a second that it is still so. `ready` says "players" and "cars" work only when the game itself says they are drawn.
- **Nobody walked.** The walk task takes one packed struct in this build, not a cell per argument: given so, its timeout was 0 and the game dropped it without a word. Puppets stood still and jumped 3 m at a time. Velocity does nothing to a ped on its feet either; its animation is what moves it. A puppet is now put in its place each frame with its walk task kept: 6 to 16 cm off, at the right gait.
- **Bullets stopped 5 m away.** The line-of-sight native the plugin measured a bullet's reach with says "blocked" at 5 m in the open, and at bushes. A ray through the world does it now (one call, about 20 microseconds).
- **The names over the picture** were shown through a window the size of the screen, sent anew each frame. Now only the part with something on it is; the status line says what it costs, and how many frames a second the game runs.
- **An empty street.** A client without a game (a bot) could be put in charge of a street. Games come first now.
- **`probe=1`** in `vicemp.ini` measures these in the game: how a ped walks for what it is told, how closely it keeps to a moving place, what rays hit. Then the same with a car: keeping it to a moving place, a ped getting in and out, and whether engine, lights, doors, tyres, windows and damage show as told. Two minutes, once, into `vicemp.log`.
- **`tools/friend_pack.py`** makes the zip a friend needs to join from another PC: the DLL, an ini with your server's address and key, and instructions.

**Walls.** The server still has no map, but the games have. Before a shot or a blast costs a player health, the server asks the games of up to three others within 120 m whether a wall of the map is in the way (`Look`, `Saw`); neither the shooter nor the victim is asked. If most of those who answer see a wall, it did not happen.

- It costs a round trip and a frame before the hit counts, 150 to 400 ms at most. `--walls 0` switches it off.
- For a blast with nobody else there, the thrower's own game is asked, so an honest player's grenade does not go through a wall.
- With only the two of them there, a bullet is still judged by the shooter's game alone. A modified client can claim a clear line then, and a friend of the victim who stands alone beside it can claim a wall.
- Only the map counts: not cars, not plants. Someone standing is hidden from a blast only if head, middle and feet are.

Seen once: the game itself froze for 30 seconds and was ended by its own watchdog, after the graphics driver reported a hang (NVIDIA Xid 109). The plugin was not in any of the stuck threads.

Two real games have still never been connected to each other.

## Added 2026-12-13 (protocol 16): no more shaking, and a review of everything

Server, bots and plugin must all be protocol 16.

- **Walkers shook.** They were drawn ahead of their newest sample, by a speed that a game's uneven frames make jump. With `walk_late=1` (the default in `vicemp.ini`) they are drawn 0.1 to 0.2 s late, on the way they really went; in the test the speed of what is drawn is off by 0.06 m/s instead of 0.25. A shot says which moment its target was drawn at, so aiming at what is seen hits. Cars are still drawn ahead. The log's status line says how evenly walkers move in the game.
- **Standing, they hopped** 0.2 m: each game stands a ped on its own ground, and the plugin put it back to the other game's height again and again. It learns the difference now.
- **One car, two players.** When two get in at once, the one the server did not hear first moves to a free seat (or gets out) after half a second, in its own game too. A new session of the same game gets the car it left back, not a second one. Cars that were somebody's go back to the game when nobody has them.
- **A mission's cars** can be ridden in and taken by guests, like street cars.
- **The host's jump** takes the others along only when its mission made it: not when it died, nor when it is another character.
- **Walls.** Where a shot starts is checked against how fast the shooter really moved, and the line is asked from its head if it claims to start elsewhere. Answering does not use up a client's packets. Going to "loading" does not undo a hit on its way.
- **Details.** A car whose driver dies goes on showing its wreck, fire and paint. A window a model does not have is not reported as broken. After a trip to another world, harm to a ped goes on being counted and what is listed is told whole at once.
- **A long frame** no longer puts the client's clock off (63 ms after a second).
- **A join** no longer runs a whole backlog of script events at once.
- **Up to four things are made at a time** in the game, not one; the farthest of the street goes when there is no room for something nearer.
- **`mp-bench`** fails when shots, street life or thrown things it was asked for do not work, and judges its own lateness by how late (3 ms at p99), not by how often.

Seen in the real game with `probe=1`: a car kept to a moving place is 0.02 to 0.14 m off; peds get in and out; engine, lights, tyres, windows, torn doors and wrecks show as told. Not right yet: the second front door does not open, and an engine set to half its health burns.

## Added 2026-12-13 (protocol 17): walls to the centimetre, verdicts of one world, a DLL that says what it is

Server, bots and plugin must all be protocol 17.

- **A wall just in front of a body stops the bullet.** With a wall at 9.52 m and a player at 10 m, the hit counted: the server gave the shooter's reach a metre to spare, and asked the others about a line that ended half a metre before the body. A shot now says whether the map itself stopped it; then its reach is taken as it is. The others are asked about the way to the body, and no further, so a wall somebody leans on does not shield them from the front.
- **A verdict is of one world.** Who is moved to another world while the others' games are asked is no longer hit, and an answer from a game that has been moved is not heard. The client drops the questions, shots and thrown things of the world it left.
- **Questions about walls have a budget**: a quarter of what a client is sent in a tick, at least one, and they are repeated only when an answer could have come. `mp-bench --witnesses 60` has 60% of the players answer them.
- **Who is hit among several.** A walker is drawn a moment late, a driver is not. A shot used to be judged by one moment for everybody; now it says how late each player near the line was drawn, and each is judged by its own. On top of the 300 ms the server goes back at most, that is up to 200 ms.
- **Back to life** only when the game's own player has died; a game that does not let it die is named in the server's log after 10 s. Bots are given a moment, as before.
- **The street** is given only to games that can share theirs (`street=1`, natives there, not lost to a fault).
- **Thrown things that lie still** are said twice a second: whoever comes near later sees them, and they can still go off when their thrower is far away.
- **The speed of a car** is asked for the car, not for its first bone (`GET_ENTITY_VELOCITY` takes a bone, -1 for the whole).
- **`vicemp.dll` says its protocol and its sources**, and `tools/friend_pack.py` reads that out of the file: a DLL of another protocol, or of other sources than those here, is refused.
- **The probe's ped and car** are made the way all others are, so one still being made when the connection goes is removed when it comes out.

Tests: 21,508 checks, release and ASan + UBSan, 0 failed. Benchmark, 100 players, half of them shooting, 60%
answering, on a machine busy with other work (so the generator marked the runs invalid): a verdict took
34 ms, 50 ms at p99, over a 20 ms round trip; none went unanswered.

Not run in the real game yet. Two real games have still never been connected to each other.

## Added 2026-12-13 (protocol 18): judged as it was, launches that count, a mission for each world

Server, bots and plugin must all be protocol 18. Each of these has a test that shows what went wrong before.

- **A shot hits the body its shooter saw.** The server went back to where a target was, but took how it stands now: somebody who dropped, took cover or got into a car while the bullet was on its way was missed. How it stood is kept with where it was.
- **A thing that is thrown has one beginning.** A rocket first heard of 40 m from the hand was shown to everybody, and its explosion cost nobody anything. All that a client says of such a thing now says where and when it began, so any one packet is enough; what has no believable beginning is neither shown nor scored.
- **Each world has its own mission.** Players in different worlds can run different ones at once, are shown only their own, and a mission goes along when its host is moved. Scripts give a world to `mission_start`, `mission_stage`, `mission_end` and `mission`; without one a mission is for everybody, as before. The `mission` event says the world, and the console's `mission` takes one.
- **Nobody stays dead for ever.** Whether a game can let its player die is said apart from whether it can shoot (`dying` in `ready`). The plugin tries five times, a second apart, then says that it cannot, and the server brings the player back; after 20 s it does so in any case.
- **A street is not emptied for nothing.** A game clears its own pedestrians and traffic only where another one really fills the street. One that cannot share its street, next to a bot or alone, keeps its own for itself.
- **Hits nobody was asked about are counted** by why: no game near that can tell, point blank, those near asked too much, too many waiting. `mp-bench --witnesses` shows them and fails when the server's own limits let more than 1% go round. Its shooters no longer all fire in the same millisecond.

A projectile's own "I have exploded" would be better than looking for an explosion where it was last seen. No native of this build is known that says it.

- **Several events share a packet.** What must arrive (hits, explosions, who joins) went out one to a packet: fifty explosions at once in a crowd of 100 were 5,000 of them in one tick.

With 100 players in one crowd, half of them shooting and throwing, the tick's p99 went from 16.2 ms to 6.6 ms
(the target is 8), measured on the same machine while it was idle.

## Added 2026-12-13 (protocol 19): one number, one wire

Server, bots and plugin must all be protocol 19.

- **Do not use protocol 18.** Two builds carry that number and do not understand each other: from `10c204f` on several events share a packet, and the build before it (`60e128c`) throws such a packet away. It joined and then missed hits, chat and who comes and goes, without a word. Nothing else changed in 19: the number is the fix.
- **The tests know the wire.** One sample of every message, and several events in one packet, are kept as one number beside the protocol they were shipped with. When the bytes change and the protocol does not, the tests fail and say what to do.
- **`tools/mixed_build.sh [REVISION]`** builds another version and plays it against this one, both ways. Different numbers: each must be told so and stay out. The same number: both must get in and hear events sent together. Run on the two builds that said 18, it fails.
- **`tools/friend_pack.py` reads the server too.** `mp-server` says its protocol and sources (`--version`), as the DLL does. The zip is made only if both speak the same protocol and both were built from the sources here. `--server-bin` names the server you run; without it, it is the newest `build*/mp-server`.

Tests: 21,619 checks, release and ASan + UBSan, 0 failed. Not run in the real game yet, and two real games have not met yet.

## Added 2026-12-13 (protocol 20): a mission is its own world's

Server, bots and plugin must all be protocol 20.

- **No mission of the world you left.** After a move the old world's mission stayed on screen until the news of the new one arrived, which takes as long as the line is bad. A `Mission` event now says for which of the player's moves it is. The old one goes with the move, one that comes late is not shown, and one that comes before its world waits for it.
- **A mission's player leads it, whoever hosts the session.** Only the session's host could bring others along when a mission moved it, so in any other world nobody followed. `ev.warp` is now taken from the player whose game runs the mission of that world, with that mission's number, and from nobody else. The plugin sends and follows by the same rule, and `hold_missions` goes by it too. The clock and the weather stay the host's.
- **A password is the same at both ends.** `tools/friend_pack.py` took passwords that the plugin read differently: one with a space at its end, one longer than a line. The rule is now one for all: 1 to 128 bytes, no control characters, no space or tab at either end. `mp-server`, `mp-bot` and the packer refuse anything else and say why; the plugin reads lines of any length. `tests/friend_pack.py` packs each kind and reads it back with the plugin's own reader.
- **Every address of the server's name is tried.** The plugin took the first answer, so a name that gave an IPv6 address on a line without IPv6 never connected. It now keeps all of them, IPv4 and IPv6 in turn, four seconds each, each with a new key and the server's key checked anew. A session that runs is left alone, unless the name gives other addresses and the old one has gone silent for two seconds.

Tests: 21,739 checks, release and ASan + UBSan, 0 failed; the plugin's self-test and the packer's test passed. Not run in the real game yet,
and two real games have not met yet.
