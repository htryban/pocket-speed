# Pocket Speed

LSPosed module for Pokémon TCG Pocket:

- **Speed**: speeds up the game's animations (1.25× to 100×).
- **Battle reveal**: in solo battles against the CPU, shows your deck's draw order and the CPU's
  hand.

## How it works

Unity 6 times each frame by the display's vsync, so faking the system clock does nothing to the
game's animations. They follow `Time.timeScale`, so the module multiplies every timeScale the
game sets by your speed. When the game reads timeScale it gets its own value back, so its
pauses (timeScale 0) and its own changes keep working.

The native library (`app/jni/pocketspeed.c`) is loaded through LSPosed's `native_init.list`.
When `libunity.so` loads, its `dlsym` import is redirected to a stub. The stub hands Unity a
wrapped `il2cpp_add_internal_call`, which swaps in wrappers for the `UnityEngine.Time` internal
calls as Unity registers them. Speed changes are applied on Unity's main thread, the next time
the game reads a `Time` value.

Only scaled game time speeds up. Things the game times with unscaled or real time stay the same:
server waits, the real clock, timers like the pack countdown, and anything driven by unscaled
time. Sound plays at normal speed.

At 50× and 100× one 60 Hz frame covers about 0.8 s and 1.7 s of game time, so most short
animations finish within a frame or two: they are skipped, not just played faster.

### Battle reveal

Solo battles run their game engine on the phone: `SoloBattleClient` → `LocalBattleClient` →
`LocalBattleServer` holds the whole game, both decks (in order; index 0 is the top) and both
hands. `app/jni/reveal.c` wraps `SoloBattleClient.OnUpdate` (called every frame of a solo battle on
Unity's main thread) and reads that state after the game's own update. Card names come from the
battle engine's card data and the game's own localization (`MasterLabelFile.CardCharacterName`).
Classes, fields and methods are looked up by name through the il2cpp API.

The game checks its own code for patches; an inline hook crashes it a few seconds later. So
`OnUpdate` is wrapped by swapping its entry in the class's vtable (heap data) instead.

Only solo battles against the CPU are covered. Versus battles keep the opponent's cards on the
server, and ranked matches are deliberately left out, so the reveal never appears in either.

## Use

- An in-game pill: **tap** = speed on/off, **long-press** = pick 1.25×/1.5×/2×/2.5×/3×/4×/10×/50×/100×, turn
  the battle reveal on/off (**Reveal**), or hide the pill until the game restarts; **drag** = move it.
- During solo battles the reveal panel sits under the pill: the CPU's hand, your next 5 draws
  (tap the panel for the whole deck), and the CPU's deck size. It updates live, including after
  shuffles. On by default.
- Settings live in the game's own data (`shared_prefs/com.trydent.pocketspeed.xml`), so each
  Android user/account has its own. Speed is off by default.
- Root/shell control:
  `am broadcast --user N -a com.trydent.pocketspeed.SET -p jp.pokemon.pokemontcgp --ef speed 2`
  (any speed from 1 to 100; `--ez enabled false`, `--ez reveal false`, `--ez show true`, `--ez dump true` → logcat tag
  `PocketSpeed`, `--ez il2cpp true` → writes a class listing to the game's `files/il2cpp-dump.cs`).

Both features are against the game's terms of service. Use them at your own risk.

## Build

`./build.sh` on the phone (Debian chroot): JDK 17+, clang + lld (no NDK; links against stub
bionic libs), aapt2, d8, zipalign, apksigner. Output: `build/PocketSpeed.apk`.
Install with `pm install --user 0`, then `pm install-existing --user <N>` for other users. Enable it in LSPosed
with Pokémon TCG Pocket in scope, then force-stop the game.

`research/` (gitignored) holds a class dump and the game's `libil2cpp.so` for reference. Never
commit or publish it: it's the game's code.

Tested with TCG Pocket 1.8.1 (Unity 6000.0.82f1, IL2CPP, Vulkan) on LSPosed 2.2.1 (API 102).
