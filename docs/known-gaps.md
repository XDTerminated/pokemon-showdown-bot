# Known gaps in the internal game model (Step 3C, 2026-08-27)

What the turn simulator (`src/bot/search/search_sim.cpp`) and its loader
deliberately do NOT model after Step 3 of the master plan. Each entry says
why it was left out and what a fix would need. Everything here is either
rare in gen9randombattle, invisible to the protocol, or priced well enough
by a simpler rule. See `docs/audit-2026-08-26.md` for the pre-Step-3 list;
items fixed there are gone from this file.

## Volatiles the server passes / tracks that the sim does not have

- **Aqua Ring, Ingrain, Curse (Ghost), Perish Song count, Focus Energy,
  Magnet Rise, Lock-On, Embargo, Telekinesis, Power Trick, Nightmare,
  Torment, Disable, Imprison, Attract, Minimize, Smack Down.** None is in
  more than a handful of randbats sets; Baton Pass would carry most of
  them (server `copyVolatileFrom`, everything without `noCopy`). A fix is
  one `int`/`bool` on `SimMon` each, on the `encoreTurns` template, plus
  the `hashSide` line.
- **Semi-invulnerable turns** (Fly / Dig / Dive / Bounce / Phantom Force /
  Shadow Force): the two-turn charge is modeled (the user spends the
  turn, the move fires next click, no switching), the invulnerability is
  not — the opponent's hit still lands on the charge turn.
- **Destiny Bond, Grudge, Spite**: untracked; Destiny Bond in particular
  makes a KO click a trade the sim prices as a clean win.
- **Future Sight / Doom Desire delay**: the hit is still immediate (the
  re-click lock is modeled). **Wish** lands a turn late (modeled).
- **Sleep Clause, Perish Song, partial-trap Grip Claw (8 turns)**.

## Abilities

- **Flash Fire's boosted state** (immunity is modeled, the 1.5x Fire
  boost after absorbing is not — the calc has no flag for it).
- **Mold Breaker / Teravolt / Turboblaze vs the on-hit reaction
  abilities** (Justified, Stamina, Weak Armor, Flame Body, ...): the calc
  suppresses breakable abilities for damage; the sim's on-hit reactions do
  not check the attacker's breaker (the reaction still fires). Rare.
- **Cute Charm, Aftermath, Innards Out, Gooey / Tangling Hair, Cursed
  Body, Mummy / Lingering Aroma / Wandering Spirit, Perish Body, Pickpocket
  / Magician, Sticky Hold vs Trick, Illusion inside the sim, Trace,
  Receiver, Power of Alchemy, Neutralizing Gas, Unnerve, Commander,
  Zero to Hero, Cud Chew, Ripen, Gluttony, Toxic Debris, Emergency Exit /
  Wimp Out, Disguise's 1/8 bust chip, Ice Face's snow reform, Schooling /
  Zen Mode / Power Construct forme changes, Supersweet Syrup, Hospitality,
  Opportunist, Mirror Armor vs Sticky Web**: unmodeled or approximated
  (see the code comments where an approximation stands).
- **Anger Shell / Berserk with multi-hit and Sheer Force edge cases**:
  the sim keys on the hit crossing 50% at the end of the click; the
  server's `checkedAngerShell` bookkeeping is not reproduced.
- **Effect Spore's status pick is 9/10/11 of every contact** (modeled) but
  its Grass / Overcoat / Goggles immunity is read at the USER (correct).
- **Harvest**: certain in sun, 50% otherwise — modeled; EV mode re-issues
  the berry (the >= 0.5 gate). Only the berry consumed IN the sim is
  remembered (a root-observed eaten berry is not seeded yet — root import
  belongs to Step 3A).

## Items

- **Eject Button / Eject Pack / Red Card**, **Mental Herb**, **Room
  Service**, **Adrenaline Orb**, **Mirror Herb**, **Ability Shield**,
  **Clear Amulet** (drop immunity), **Punching Glove**, **Loaded Dice**
  beyond the multi-hit count, **Utility Umbrella**, **Protective Pads**
  (contact immunity), **Berries other than Sitrus / Lum / Chesto** (the
  pinch berries, Salac / Liechi / Petaya, the resist berries), **Custap**,
  **Metronome** (the item), **Shell Bell**, **Big Root**: unmodeled.
- Every sim consumer of a held item now reads `Combatant::heldItem()`
  (empty once `itemGone`), so a knocked-off item never keeps acting even
  when a root builder left its name in `item`.

## Moves

- **Beat Up** is priced as one hit of the summed per-member power with the
  user's Attack (the server rolls each hit separately; the total is the
  same, the crit / Sash interaction is not).
- **Counter / Mirror Coat / Metal Burst** return 2x / 2x / 1.5x of the last
  hit taken THIS turn; the server's "last damage from an opponent" also
  counts hits from earlier in the same turn by a different mon (doubles
  only) and requires the user to move after the hit — modeled via
  `movesFirst`; the -5 priority makes that the normal case.
- **Fickle Beam**: 30% double power — sampled roll / EV 1.3x with the
  widened band feeding `hpUncertainty`; the chance-free gate refuses it.
- **Stomping Tantrum / Temper Flare**: "last move failed" is read as "an
  attempted click that left no `lastMove` behind" (the server's
  `moveLastTurnResult === false`); a click blocked by Protect counts as
  failed on both. A `|cant|` (full paralysis) counts on neither.
- **Lash Out**: doubles when one of the user's stats was lowered this
  turn (foreign drops through `applyForeignBoosts`); self-inflicted drops
  (Close Combat) do not count on the server either.
- **Rage Fist**: `timesAttacked` counts every move hit that reached real
  HP (a Substitute taking it does not count) — server-exact; the root
  seeds both sides from `|-damage|` lines without a `[from]` tag
  (`BattleState::ourTimesAttacked`, `ObservedPokemon::timesAttacked`).
- **Encore's same-turn override** rewrites a SLOWER target's click to its
  last move (modeled); an Encore into a mon whose last move is out of PP,
  or into Struggle, is not special-cased.
- **Magic Bounce** reflects reflectable moves (hazards, status, Taunt,
  Encore, Leech Seed, Yawn ...) — the bounced move is executed BY the
  bouncer against its user with the bouncer's own click state preserved.
  Magic Coat (the move) is not modeled.
- **Psychic Noise's Heal Block blocks EVERY heal** on its target for two
  turns (drain, Leftovers, Black Sludge, Grassy Terrain, Wish, Leech
  Seed's drain, Ice Body / Rain Dish / Dry Skin, Sitrus) — this follows
  the server's `healblock.onTryHeal`, not the folk rule that Leftovers
  keeps working. Regenerator's switch-out heal is NOT blocked (the volatile
  ends before it).
- **Outrage-class fatigue** confuses for 2-5 turns (sampled) / 3 (EV);
  the lock is 2-3 clicks total (sampled random(2,4)) / 2 (EV & solver).
  Sleep ends the lock silently; Own Tempo skips the confusion.
- **Partial trapping** lasts 5-6 turns (sampled) / 5 (EV); Grip Claw's 8
  is not read; the chip is 1/8 (Binding Band 1/6); the trap ends when the
  trapper leaves. Ghost-types and Shed Shell are free to switch.
- **Throat Chop** silences sound moves for 2 turns (modeled); **Taunt**'s
  +1 when the target already moved is modeled; **Torment / Disable /
  Imprison** are not.
- **Screen-breakers** remove the target side's screens before damage
  whenever the move can hit (a Ghost blanks Brick Break); **Ice Spinner**
  clears the terrain; **Ceaseless Edge / Stone Axe** lay their hazard on a
  connected hit (through a Substitute too, as on the server).
- **Steel Roller / Splintered Stormshards / Defog vs Terrain** partly
  modeled (Defog clears the terrain; the other two are not in randbats).
- **Random crits** (1/24) are still unmodeled everywhere; always-crit moves
  are.

## Solver / search

- The chance-free gate refuses every new chance source (contact / on-hit
  status abilities, Fickle Beam, chance-gated self boosts via the existing
  secondary rule, Dire Claw / Tri Attack via `secondaryChance`); the
  residual-phase chances (Harvest 50%, Shed Skin 1/3) are not click
  chances and are not judged by it — they only exist in sampled mode.
- The MCTS child key carries a legality fingerprint (`mcts::legalityKey`)
  so a node's frozen action list is never reused under a different lock
  state; the sim additionally resolves any lock-forbidden click as the
  locked move (`search_internal.h lockedClick`), so an out-of-date list
  can no longer execute an illegal move.
