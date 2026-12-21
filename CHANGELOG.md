# Changelog

## 1.0.33 beta - 2026-12-21
Game version 2.07.03 (build 1.0.0.4090).

### Fixed
- "Insufficient camp funds" on camp missions although the camp has plenty, and shops or the bank refusing a purchase
  although you have the money. Items and resources added with the trainer on game 2.07 could carry a wrong
  refinement level. The game showed them, but could not spend them. New items are added correctly now.
- Saves that already have this problem are repaired by the trainer a few seconds after the save loads. Nothing to
  do by hand: load the save with 1.0.33, then save the game again.
## 1.0.32 beta - 2026-12-21
Game version 2.07.03 (build 1.0.0.4090).

### Added
- Items > Add item: with "Pick several" on there are two new buttons. "Pick all shown" marks every item in the list
  (a whole category, or a search result), so one press of the Add button adds them all. "Clear picks" unmarks them.
  Quest and key items are left out, as before. New button names are English only for now.
## 1.0.31 beta - 2026-12-20
Game version 2.07.03 (build 1.0.0.4090).

### Fixed
- Weather: the light flickered with Clear sky (most visible right after rain). On game 2.07 the game sets two of the
  weather values itself every frame, and Clear sky kept writing them too, so they flipped back and forth several times
  a second. The trainer leaves those two values to the game now; Clear sky still clears rain, clouds and fog.
- Weather: going back to "Dynamic" after Overcast, Rain, Storm or Fog kept that preset's cloud height and cloud speed,
  so clouds kept appearing and vanishing. Dynamic now resets them to the game's own values.
## 1.0.30 beta - 2026-12-18
Game version 2.07.03 (build 1.0.0.4090).

### Fixed
- Movement speed did nothing while running; only sprinting and flying got faster. On game 2.07.03 a normal run asks
  for a little under 3 m/s, and the "Sprint cutoff" default was 3, so running counted as walking. The default is now
  2.4 (a saved 3 moves to 2.4) and the slider goes down to 1. Walking still stays at normal speed.
- Movement speed: the "stop like normal" check from 1.0.29 now keeps its numbers per character copy, so a mod that
  changes the speed of one copy can no longer hold the boost back.

### Changed
- Trainer report (Support page): lists the options and values that are set, and one "Run speed" line that says how
  often the boost was applied and what held it back (walking, braking, riding, flight). Unfinished research features
  are one short line now instead of a long "Not on this version yet" list; nothing is missing for players.
## 1.0.29 beta - 2026-12-17
Game version 2.07.03 (build 1.0.0.4090).

### Fixed
- Flight stopped and left you hanging in the falling pose when you had already opened the glide yourself before turning
  flight on (jump, glide, then F / LB + A); after a few seconds the game then moved you back to an earlier spot. The
  trainer's own key press closed your glide. It now keeps a glide that is already open.
- A glide that closes during flight is opened again from 4 m above the take-off point (was 10 m), so a low hover no
  longer stays in the falling pose.
- Movement speed: the character slid on after you let go of the move key (at x2 about twice the normal stopping
  distance). The boost is now off while the game brakes, so you stop like normal.
- A long message about Transmog, Abyss Links and "Open a game page" appeared on screen about a minute after every game
  start (new in 1.0.28). Those are unfinished features; nothing was switched off. The message is gone.

## 1.0.28 beta - 2026-12-17
Game version 2.07.03 (build 1.0.0.4090).

### Fixed
- Flight stopped and left you floating with no steering when it was turned on low above the ground (before the glide
  opened). Flight now steers by the camera and no longer depends on the game's own movement, so it keeps flying at any height.
- True flight right after a jump (F / LB + A) did not lift off: you sank back to the ground and then ran at flight speed
  while dragging along it. It now lifts you into the air first, and flight ends the moment the game has you on the ground.
- Diving at a low Flight speed dropped you out of flight as soon as the dive key went down.
- Flying into a slope or a roof ends the flight and you walk normally (no more sliding along the ground at flight speed).

### Changed
- Flight speed is one steady scale now: 1 is slow and exact, 8 (default) is fast, 40 is the top speed. Shift still flies faster.
- You fly where the camera looks (W forward, S back, A / D sideways), also while hovering.
- Self-repair after a game update compares with the current game build (2.07.03) instead of builds from September, checks
  more of the trainer's addresses and no longer switches a feature off over a pattern the working build never used.

Tested on 2.07.03: true flight and free flight - take-off after a jump, steering in every direction, hovering, climbing
to 2,600 m, diving back to the ground and walking on, at Flight speed 1, 2, 3 and 8.
Not tested: flight with a controller, bow snap aim (its camera reading was updated for 2.07.x).

## 1.0.27 beta - 2026-12-17
Game version 2.07.03 (build 1.0.0.4090). Made and tested for the 2.07.03 game update. Still works on 2.07.01.

### Fixed
- After the 2.07.03 game update the trainer started in update safe mode: the Items page (add item, silver, camp), teleport
  and Nexus travel, game speed / weather / time, perfect parry and auto counter, skills, trust, pets, mounts, ride in town
  and dispatch missions were off. All of them are ported to the new game build and on again.

Tested on 2.07.03: add item and silver, camp resources, teleport (instant and Nexus travel to the map marker), free flight,
game speed / time / weather switches, mounts, ride in town, stealth, skill lending and every feature switch on and off.
Not tested in a fight on 2.07.03: perfect parry, auto counter, damage multiplier.

## 1.0.26 beta - 2026-12-16
Game version 2.07.01 (build 1.0.0.4014).

### Fixed
- Items page showing "No storages found yet" on some starts, and god mode / player features not taking effect, when
  another mod also hooks the game's movement code (seen with Wyvern Bounty Carrier). The trainer used that movement code
  to tell which character is you; without it, it searched the game's character list 64 entries at a time and started
  over each time the game moved that list, so it could miss Kliff for the whole session. While Kliff is not found yet it
  now checks the whole list at once, keeps its place when the list moves, and also asks the game's own controller which
  body it drives. Tested with the movement code ignored from the first start: Kliff and every storage were found at once.

## 1.0.25 beta - 2026-12-15
Game version 2.07.01 (build 1.0.0.4014).

### Fixed
- God mode / infinite stamina / no fall damage now work next to Winged Kliff (WingedKliffMenu.asi) and other mods that
  hook the game's damage code. Before, the trainer saw another mod's change at the start of that code and turned god
  mode off. It now checks the game's original code under the other mod's change and runs on top of it, so both mods
  work. Tested with Winged Kliff 5.1.9: a fall that took Kliff's full health was blocked, and Winged Kliff's own code
  still ran.
- Free flight, True flight, super run, super jump and teleport: when another mod hooks the start of the movement code,
  the trainer no longer also requires the rest of that code to be unchanged. A player with Winged Kliff and many other
  mods had these turned off because of that check.

## 1.0.24 beta - 2026-12-15
Game version 2.07.01 (build 1.0.0.4014).

### Fixed
- God mode / infinite stamina could stay "not available on this version" for good. The trainer saves which game code
  it can use the first time it runs on a game version. If another mod had changed that code at that moment, the feature
  stayed off even after the mod was removed. Features that are off are now checked again at every start (a few
  seconds, in the background).

## 1.0.23 beta - 2026-12-15
Game version 2.07.01 (build 1.0.0.4014).

### Fixed
- Camp page: setting or adding Camp Funds, Provisions, Timber, Stone or Armaments puts them in the camp again. On game
  2.07.01 the trainer could not read the storage names, so it did not find the camp and added the resources to your bag
  instead, where camp missions and buildings cannot use them ("not enough funds"). Storages also show their real names
  again in Items (for example Camp) instead of "Storage #0".

## 1.0.22 beta - 2026-12-12
Game version 2.07.01 (build 1.0.0.4014).

### Fixed
- Damage multiplier and one-hit kill work again. Game update 2.07 rebuilt the game's combat-hit code, so the trainer
  could no longer tell real combat hits apart and left all damage unchanged. It now reads the new layout from the
  game's own code. Tested in fights: x5 multiplies a sword hit five times, one-hit kill takes exactly the enemy's
  remaining health. Enemies the game protects (for example story characters that must not die) are still left alone.
- Free flight, True flight, super run, super jump and mount speed now work next to other mods that hook the game's
  movement code, such as MasterLooter.asi and Regimented Kliff.asi. Before, the trainer turned these off with
  "not on this version". It now checks that the rest of that game code is unchanged and works on top of the other mod.

## 1.0.21 beta - 2026-12-11
Game version 2.07.01 (build 1.0.0.4014). Made and tested for the 2.07.01 game update.

### Fixed - game update 2.07.01
- The trainer works again on game version 2.07.01. On a game version it has not been checked on, the trainer keeps
  most features off so nothing writes to moved game data. 2.07.01 moved some game code by a few bytes; those addresses
  are now checked and updated, so every feature that worked on 2.07.00 is back.
- For game version 2.07.00 use trainer 1.0.20 (Old files on Nexus).

## 1.0.20 beta - 2026-12-11
Game version 2.07.00 (build 1.0.0.3999).

### Fixed
- On some PCs the trainer window opened but no feature worked (god mode, stamina, jump, add item and others did
  nothing). trainer.log showed "failed to install hook" for almost every feature. The trainer needs a little memory
  close to the game's code for each feature, and it asked for it 15-30 seconds after the game started - on those PCs
  that memory was already in use by then. The trainer now reserves it right when it loads.
- trainer.log now says why a hook could not be installed, which makes reports like this quicker to solve.

## 1.0.19 beta - 2026-12-10
Game version 2.07.00 (build 1.0.0.3999). Made and tested for the 2.07.00 game update only.

### Fixed - game update 2.07.00
- The trainer works again on game version 2.07.00. The update removed internal names the trainer used to find several
  game tables, and moved some game code. The trainer now finds the tables by their contents and uses checked addresses
  for the moved code. This brings back:
  - Auto parry / auto counter / perfect parry and evade.
  - Weather and wind (fog, clouds and wind were not changing), time freeze and set time, game speed.
  - Skill lending (the skill list was empty), dispatch missions (camp), Places and Nexus travel.
  - Trust / friendly, pets, mounts, riding mounts and the dragon in town, counter unblockables.
  - Equipment / dye, super invisibility, custom item names.
- Forge closed the game a few seconds after loading a save on 2.07.00. Forge saved perks and level stats in the wrong
  size, so the game read most of them as empty - harmless before 2.07.00, but now some of them reached the game as
  perks it has no data for. Forge now writes them the way the game stores them.
- Forge: perks are now limited to the perks that real items in the game carry, at most at the highest level those
  items have. Saved recipes with other perks still load: those perks are skipped (listed in trainer.log) and the
  levels are lowered to the game's maximum. Stats (HP, attack, defense, speed, resistances) are not affected.

## 1.0.18 beta - 2026-12-05
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### Fixed
- Items, Add item and Forge did not work next to the mod "Better Loot Feed and Tooltips" (ItemPricesAndTypes.asi): item
  names were missing and the item list never loaded. That mod hooks the game's item table lookup, and the trainer did
  not recognise the lookup with the hook on it. The trainer now finds it either way, and both mods work together.
  Reported on Nexus.

## 1.0.17 beta - 2026-12-05
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### Fixed
- "Error Code 298648703" kicked you to the title screen, often right after finishing a mission. With Bigger storage on,
  a storage holds more slots than the game's own limit for it, and the game's bag check raised this error the next time
  it looked. The trainer now blocks that error inside the game, so it no longer logs you out. Tested with up to 1000
  slots; the trainer still allows at most 700. Reported on Discord and Nexus.
- Bigger storage did not go back after a restart. Turning it off only restored storages changed in the same game session,
  and the game keeps the bigger size in your save. Turning it off now puts every storage back to the game's own limit,
  also after a restart - never below what you already carry, so no item is lost (the game may then show the bag as
  over-full until you free some space). Reported on Nexus.
- Storages showed as "Storage #N" with "?" icons and the Camp page could not find your camp on 2.06.01: the trainer
  looked up the game's storage list under an old name. Storages show their real names again and the Camp page works.
  Reported on Nexus.
- Items > Add item stacked weapons and armour: adding the same weapon twice gave one slot with "2" instead of two items.
  Gear now gets its own slot for every piece; normal items (food, materials) still stack.

## 1.0.16 beta - 2026-12-03
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### Fixed
- Auto counter and auto parry did nothing while you played Damiane or Oongka. The trainer always thought Kliff was the
  character in control: all three share one controller in the game, and the trainer followed the part of it that
  always points to Kliff. It now follows the character you actually switched to (hold F1), so attacks aimed at Damiane
  or Oongka count as aimed at you. Auto counter tested in fights as Damiane and Oongka. Reported on Discord.

## 1.0.15 beta - 2026-12-03
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### Fixed
- PlayStation controllers (DualSense, DualSense Edge, DualShock 4): the camera and stick sensitivity was far too high
  with the trainer installed, and the game showed Xbox buttons before the controller was touched. The trainer gave
  the game a second, virtual Xbox copy of the controller on top of the game's own PlayStation support, so every stick
  movement counted twice. The game now only sees your real controller; the trainer panel still works with it.
  Reported on Nexus.
- Items don't decrease caused FPS drops and stutter. Several times a second it rebuilt the trainer's whole item list
  (names, pictures, categories, sorting) on the game's own thread, which takes long with a big inventory. It now only
  reads how many of each item you have. Reported on Nexus.

## 1.0.14 beta - 2026-12-02
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### New
- Items > Refine all gear: refines every piece of gear in your bag and everything you wear in one go, to the level you
  pick (+0 to +10, hold Shift and click). Each item stops at its own highest level (riding gear and similar items
  have none), tools are left alone. Open the game's inventory again to see the new levels. Requested on Nexus.

### Fixed
- The game crashed with DLSS Frame Generation on when another mod hooks the game's screen first (for example
  PywelNatureSounds.asi), often while the Items page was open. With DLSS the work goes through NVIDIA Streamline, which
  1.0.13 did not recognise, so the trainer still guessed the graphics queue. It now reads the queue straight from the
  game's swapchain, the one Present uses, and never guesses with Frame Generation. Reported on Discord.
- Free Flight lifted you off the ground when you pressed E to interact. E / Q (up / down) now only work in flight
  started with F in the air; Free Flight itself climbs with Caps Lock and goes down with Ctrl. Reported on Discord.

## 1.0.13 beta - 2026-12-01
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### Fixed
- The game stopped responding and crashed a few minutes in with DLSS / FSR Frame Generation on, when another mod that
  hooks the game's screen (for example PywelNatureSounds.asi) loads before the trainer. The trainer then had to guess
  which graphics queue to draw on, and with Frame Generation that guess could land on the wrong one. It now draws on the
  queue the game's own Present uses (the same one the Steam and Discord overlays use), and with Frame Generation on it
  waits instead of guessing. Reported on Discord.
- Options you switched on came back switched off after a restart, and changed values (speeds, multipliers) went back
  to their defaults. Options that need game data (mounts, no guard tackle, no item cooldowns...) were switched on again
  too early, before you were in the world, failed, and were then saved as off. They now wait until you are in the
  world, and changed values are restored as well. Reported on Discord.
- Weapon / gear switching with an Appearance look set: the trainer only adds its own parts to the list of parts to
  take off for slots where it changed the look.

## 1.0.12 beta - 2026-11-30
Game version 2.06.01 (build 1.0.0.3850). Also works on 2.06.00 (build 1.0.0.3840).

### Fixed
- Game update 2.06.01: the options that waited for a trainer update work again (parry / evade / auto parry / auto
  counter, game speed and time, Items page, skill lending, trust, pets, riding in towns, Nexus travel).
- The game crashed when a weapon or other piece was unequipped or switched (any slot set to empty) since 1.0.11. The
  Appearance page's hooks changed the game's list of parts to take off, also when a slot was emptied. They now leave
  unequipping alone, and they only go in once you set a look. Reported on Nexus and Discord.

### New
- Settings > Panel key > Controller: pick the controller combo that opens the trainer (LB + D-pad Down, LB + RB +
  D-pad Down, Back + D-pad Down) or switch it off. Buttons still held when the panel opens no longer click through
  the menu. Requested on Nexus.
- Settings > Combat keys: the block and attack keys Auto parry and Auto counter press (before: always right / left
  mouse button). Reported on Discord.

## 1.0.11 beta - 2026-11-29
Game version 2.06.00 (build 1.0.0.3840).

### New
- **Appearance page** (hidden since 1.0.1, now finished): change how each worn piece looks.
  - LOOK: pick any other item's look for the slot from an icon grid with search. Your item keeps its own stats.
    "Own look" goes back to the item's real look. Looks made for other bodies can be shown with a checkbox.
  - COLOR: dye the piece with the game's own dye system. Colors stay in your save.
  - Outfits: save the looks of all slots as an outfit and put it on again later.
  - "Hide" a piece does not work on this game version yet; the button stays greyed out until it does.

## 1.0.10 beta - 2026-11-29
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- Short stutter every 2 seconds, on every PC (most noticeable with high frame rates and Frame Generation). To keep
  the game data it reads loaded, the trainer refreshed about 84,000 table entries every 2 seconds in one go on the
  game's own thread (about 50 ms each time). It now refreshes a small part every frame. Reported on Nexus and Discord.
- Auto parry and auto counter did nothing in some sessions, and the log repeated "controlled body has no native
  character identity". Depending on where Windows placed some of the trainer's memory, the trainer could not tell which
  character you play, so no attack counted as aimed at you. Fixed. Reported on Discord.
- Auto counter could teleport you into the sky or far away on the ground. "Counter: turn to face the attacker" is
  switched off on this game version until it is fixed; auto counter works without it.

## 1.0.9 beta - 2026-11-28
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- Items page: item pictures were missing (dark slots with a "?" or only the name) since 1.0.6. The item list is built
  in the background while the game loads, and it could finish before the game had loaded the icon names. It now waits
  for them.

## 1.0.8 beta - 2026-11-28
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- The game crashed when Frame Generation was switched on or off (or changed) in the game's settings while the trainer
  was running. The trainer's overlay kept a hold on the game's old screen buffers, so the game could not create its new
  ones. The overlay now only holds them while it draws a frame. Tested with AMD FSR Frame Generation: switching it
  off and on works with the trainer running.

## 1.0.7 beta - 2026-11-28
Game version 2.06.00 (build 1.0.0.3840).

### Other
- Trainer reports now say WHY a feature shows "Not on this version yet", and list game code that another mod has
  already changed (with the mod's file name). When another mod patches the same game function the trainer needs, the
  trainer switches that feature off to stay safe - with a long list of ASI mods this can turn off God mode, flight or
  super run. The report now shows which mod it is, so you can move that one mod out and test again.
- Trainer reports now include the trainer log. Before, the report always said "trainer.log: (not found)" because the
  log is open while the game runs.

## 1.0.6 beta - 2026-11-28
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- Items > Add item could still stay on "ADDING..." for some players. Until now an add only ran inside the game's own
  movement update; when that update did not run (a game menu or map open, or something else on the PC keeping it from
  running), the item never arrived. An add that has waited 6 seconds now also goes in through the trainer's second
  game-thread tick, even while a game menu is open. Reported on Nexus.
- Opening the Items page the first time froze the game for about a second (longer on slower PCs): the full item list
  (8,378 items) was built in the middle of a frame. It is now built in the background while the game loads.

## 1.0.5 beta - 2026-11-28
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- Items > Add item could stay on "ADDING..." even in the open world. The trainer waits for a short quiet moment
  between the game's own inventory / equipment / trust saves before it adds anything, and while looting, with
  "Items don't decrease" or in busy towns that moment never came. An add that has waited 3 seconds now goes in as
  soon as no save is actually running. Reported on Nexus.
- The trainer showed the game as "1.0.0.3840" (the exe's file version), which reads like game 1.0. It now shows
  "game 2.06.00 (build 1.0.0.3840)". Reported on Nexus.

- The first time you opened the trainer, the game froze for a moment while it loaded the painted panel images
  (about 0.8 s here, longer on slower PCs). They now load in the background at startup, and the panel no longer checks
  those files on disk while it is open (a possible cause of stutter on slow disks). Reported on Nexus.

### Other
- Trainer reports now include the game version, the save-guard counters and how long the panel took to open, so
  stutter and freeze reports can be tracked down.

## 1.0.4 beta - 2026-11-27
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- No fall damage did nothing on game 2.06: the game now reports a landing as damage the character does to itself,
  which the old check did not recognise. Falls from any height are harmless again. Reported on Nexus.
- Health regen only healed Kliff. It now heals Damiane and Oongka too (every party character the trainer tracks).
  It still never revives a fallen character. Reported on Nexus.

## 1.0.3 beta - 2026-11-27
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- Items > Add item could look stuck on "ADDING..." with nothing in your inventory. The add runs on the game's own
  update, which pauses while the game's inventory, map or another menu is open - the item was only added after the
  menu closed. The page now says so ("Waiting for the game - close the game menu or map and the item is added").
  Reported on Nexus.
- An add that fails inside the game now ends as "Item was not added" instead of staying on "ADDING..." for good.

## 1.0.2 beta - 2026-11-27
Game version 2.06.00 (build 1.0.0.3840).

### New
- True flight reworked: you fly in the game's own glide pose (the cloak opens like wings) instead of floating in the
  falling pose. Speed builds up and carries on, the hover drifts gently, Shift flies faster, and when the glide closes
  (for example after touching a cliff) it opens again by itself.
- With a controller, the body leans into a head-first dive as you fly faster (the game's own skydive pose).
- Settings for it on the Movement page: "Classic flight pose (no glide)" brings the old floating pose back, and
  "Flight momentum" sets how heavy the flight feels (0 = instant like before).
- Damage dealt can now be set to 0 (no damage) - for practising combat. Requested on Nexus.

### Fixed
- True flight no longer starts on the ground. F / LB + A only start it in the air or together with a jump; walking and
  running stay normal, and landing ends the flight.
- Game 2.06: the trainer could not tell which character you play, so some equipment features found nothing. Fixed.

## 1.0.1 beta - 2026-11-27
Game version 2.06.00 (build 1.0.0.3840).

### Fixed
- Infinite Stamina: the game moved stamina to a different stat in 2.06, so the bar drained while sprinting, climbing,
  fighting and gliding. It now stays full, including the slow drain while gliding.
- Infinite Focus (spirit): the same move in 2.06 - now locked on the new stat.
- Super run: on 2.06 a normal run is about half as fast as before, so only sprinting got the boost. Running is boosted
  again (Sprint cutoff default 3; a saved 6 from 1.0.0 moves to 3).

### New
- Languages: Settings > Language. Simplified and Traditional Chinese, Japanese, Korean, Russian, Polish, German, French,
  Italian, Spanish, Brazilian Portuguese and Turkish (machine-made drafts, corrections welcome). Chinese, Japanese and
  Korean letters load from Windows' own fonts. Anyone can add a language: CrimsonTrainer\lang\_template.json and
  lang\README.txt.
- Settings page (replaces Info): language, the key that opens the panel, FPS counter, classic or painted look, about and
  trainer report.
- Panel key: Settings > Panel key - press any key to use it instead of INSERT. Messages name the key you chose.

### Changed
- Appearance (Live Transmog, F9) and the Dye and Transmog parts of the Items page are hidden for now. They come back
  with a proper transmog and dye system.

## 1.0.0 beta - 2026-11-27
First public version.
