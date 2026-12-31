# Known gaps — the single list of what the sim, the model and the agent do not do

One list, grouped by subsystem, merged by master plan Step 5 (2026-08-27)
from Step 3C's simulator list, the state audit's LOW list, the mechanics
audit's LOW list and the surviving open items of the 2026-08-11 review
(docs/internal/archive/review-2026-08-11.md). Every line says **by design** (left
out on purpose: rare in gen9randombattle, invisible to the protocol, or
priced well enough by a simpler rule) or **open** (a real gap someone may
close; the master plan step that owns it is named where one does). Items
fixed in Steps 1-3 are gone from this file; docs/internal/audit-2026-08-26.md,
docs/internal/state-audit-2026-08-26.md and docs/internal/mechanics-audit-2026-08-26.md keep
the pre-fix lists. Every other doc points here instead of keeping its own.

## Turn simulator (`src/bot/search/search_sim.cpp`) — volatiles

- **Aqua Ring, Ingrain, Curse (Ghost), Perish Song count, Focus Energy,
  Magnet Rise, Lock-On, Embargo, Telekinesis, Power Trick, Nightmare,
  Torment, Disable, Imprison, Attract, Minimize, Smack Down** — by design.
  None is in more than a handful of randbats sets; Baton Pass would carry
  most of them (server `copyVolatileFrom`, everything without `noCopy`). A
  fix is one `int`/`bool` on `SimMon` each, on the `encoreTurns` template,
  plus the `hashSide` line.
- **Semi-invulnerable turns** (Fly / Dig / Dive / Bounce / Phantom Force /
  Shadow Force) — open. The two-turn charge is modeled (the user spends the
  turn, the move fires next click, no switching), the invulnerability is
  not: the opponent's hit still lands on the charge turn.
- **Destiny Bond, Grudge, Spite** — open. Destiny Bond in particular makes
  a KO click a trade the sim prices as a clean win.
- **Future Sight / Doom Desire delay** — open (Phase 3c territory: missing
  state, not missing dispatch). The hit is still immediate; the re-click
  lock is modeled; the legality window IS tracked. **Wish** lands a turn
  late (modeled).
- **Sleep Clause**, **Perish Song**, **Grip Claw's 8-turn partial trap** —
  by design.
- **EV-mode speed ties are us-first** everywhere except the stochastic
  solver (sampled mode coin-flips, forced mode branches) — by design; the
  bias is in our favour and the exact solvers do not inherit it.
- **EV mode is a ≥ 0.5 majority-vote discretization**, not an expectation,
  for act chance, Protect, secondaries and Harvest; `hpUncertainty` is the
  patch that detects the smeared-roll consequence after the fact — by
  design until Phase 3c's `Dice` policy object replaces the ternaries.
- **All our residuals resolve before all theirs** in `endOfTurn` (server
  interleaves by speed) — by design (±1 turn on residual races only).
- **Greedy opponent replacement and pivot target** inside the tree
  (`bestReplacement`, `replaceFainted`): the search cannot discover them
  bringing in a counter — open (architecture Phase 3a, Step 7).

- **Glaive Rush's drawback** (Baxcalibur: double damage taken until its next
  move) — open.

## Turn simulator — abilities

- **Flash Fire's boosted state** — open (immunity modeled; the 1.5x Fire
  boost after absorbing is not — the calc has no flag for it).
- **Mold Breaker / Teravolt / Turboblaze vs the on-hit reaction abilities**
  (Justified, Stamina, Weak Armor, Flame Body …) — by design (rare): the
  calc suppresses breakable abilities for damage; the sim's reactions still
  fire.
- **Dancer, Synchronize, Bad Dreams, Poison Puppeteer's confusion, Terapagos's
  Stellar forme** — open, a handful of sets each (found by the 2026-12-30
  comparison against the server).
- **Cute Charm, Aftermath, Innards Out, Gooey / Tangling Hair, Cursed
  Body, Mummy / Lingering Aroma / Wandering Spirit, Perish Body, Pickpocket
  / Magician, Sticky Hold vs Trick, Illusion inside the sim,
  Receiver, Power of Alchemy, Neutralizing Gas, Unnerve, Commander, Zero to
  Hero, Cud Chew, Ripen, Gluttony, Toxic Debris, Emergency Exit / Wimp Out,
  Disguise's 1/8 bust chip, Ice Face's snow reform, Schooling / Zen Mode /
  Power Construct forme changes, Supersweet Syrup, Hospitality,
  Opportunist, Mirror Armor vs Sticky Web** — by design: unmodeled or
  approximated (see the code comments where an approximation stands).
- **Anger Shell / Berserk with multi-hit and Sheer Force edge cases** — by
  design: the sim keys on the hit crossing 50% at the end of the click; the
  server's `checkedAngerShell` bookkeeping is not reproduced.
- **Effect Spore** picks its status 9/10/11 of every contact (modeled); its
  Grass / Overcoat / Goggles immunity is read at the USER (correct).
- **Harvest**: certain in sun, 50% otherwise — modeled; EV mode re-issues
  the berry (the ≥ 0.5 gate). Only a berry consumed IN the sim is
  remembered; a root-observed eaten berry is not seeded — open (small).
- **Truant, Slow Start, Speed Boost** parity is seeded from turns on the
  field (modeled); **Emergency Exit** is invisible on the live server (only
  the forced-switch request) and still logs as a pivot — by design.

## Turn simulator — items

- **Eject Button / Eject Pack / Red Card, Mental Herb, Room Service,
  Adrenaline Orb, Mirror Herb, Ability Shield, Clear Amulet (drop
  immunity), Punching Glove, Loaded Dice beyond the multi-hit count,
  Utility Umbrella, Protective Pads (contact immunity), berries other than
  Sitrus / Lum / Chesto (the pinch berries, Salac / Liechi / Petaya, the
  resist berries), Custap, Metronome (the item), Shell Bell, Big Root** —
  by design: unmodeled.
- Every sim consumer of a held item reads `Combatant::heldItem()` (empty
  once `itemGone`), so a knocked-off item never keeps acting even when a
  root builder left its name in `item` (fixed in Step 3C).
- **Focus Sash in EV mode** reads "the max roll KOs" as the sash having
  been needed — by design (known imprecision, audit 2026-08-26).

## Turn simulator — moves

- **Beat Up** is priced as one hit of the summed per-member power with the
  user's Attack — by design (the server rolls each hit separately; the
  total is the same, the crit / Sash interaction is not).
- **Counter / Mirror Coat / Metal Burst** return 2x / 2x / 1.5x of the last
  hit taken THIS turn, modeled via `movesFirst`; the server's "last damage
  from an opponent" also counts an earlier hit by a different mon (doubles
  only) — by design.
- **Fickle Beam**: 30% double power — sampled roll / EV 1.3x with the
  widened band feeding `hpUncertainty`; the chance-free gate refuses it.
- **Stomping Tantrum / Temper Flare**: "last move failed" is read as "an
  attempted click that left no `lastMove` behind"; a click blocked by
  Protect counts as failed on both; a `|cant|` counts on neither — modeled.
- **Lash Out** doubles when one of the user's stats was lowered this turn
  (foreign drops through `applyForeignBoosts`; self-inflicted drops do not
  count, as on the server).
- **Rage Fist** `timesAttacked` counts every move hit that reached real HP
  (server-exact); the root seeds both sides from `|-damage|` lines without
  a `[from]` tag.
- **Encore's same-turn override** rewrites a SLOWER target's click to its
  last move (modeled); an Encore into a mon whose last move is out of PP,
  or into Struggle, is not special-cased — by design.
- **Magic Bounce** reflects reflectable moves (executed BY the bouncer
  against its user with the bouncer's click state preserved); **Magic
  Coat** (the move) is not modeled — by design.
- **Relic Song's and Double Shock's type change** — open (one set each).
- **Multi-hit moves** trigger Rocky Helmet, Rough Skin, Stamina and Weak Armor
  once per EXPECTED hit, not per rolled hit — by design.
- **Psychic Noise's Heal Block blocks EVERY heal** for two turns (server
  `healblock.onTryHeal`; Regenerator's switch-out heal is not blocked).
- **Outrage-class fatigue** confuses for 2-5 turns (sampled) / 3 (EV); the
  lock is 2-3 clicks total (sampled) / 2 (EV & solver). Sleep ends the lock
  silently; Own Tempo skips the confusion.
- **Partial trapping** lasts 5-6 turns (sampled) / 5 (EV); chip 1/8
  (Binding Band 1/6); ends when the trapper leaves; Ghosts and Shed Shell
  are free to switch. Grip Claw's 8 — by design.
- **Throat Chop** 2 turns and **Taunt**'s +1 when the target already moved
  are modeled; **Torment / Disable / Imprison** are not — by design.
- **Screen-breakers** remove the target side's screens before damage
  whenever the move can hit (a Ghost blanks Brick Break); **Ice Spinner**
  clears the terrain; **Ceaseless Edge / Stone Axe** lay their hazard on a
  connected hit (through a Substitute too).
- **Steel Roller / Splintered Stormshards** — by design (not in randbats);
  Defog clears the terrain (modeled).
- **Random crits** (1/24) and high-crit-ratio moves (Stone Edge ×72 sets,
  ~6% expected damage) — by design everywhere; always-crit moves are
  modeled.
- **Roost on a pure Flying-type** → typeless instead of Normal; **Aura
  Wheel / Tera Starstorm / Double Shock** typing; **Stellar STAB**
  (Terapagos only); **evasion / accuracy stages** (no users in the pool);
  **Gravity**; **Curse's target field** letting Good as Gold blank it (no
  Ghost Curse user in the pool) — by design (mechanics audit LOW).
- The **`-fail` verdict** on their slot after our damaging move with a
  secondary drop (Icy Wind into Clear Body) counts as a failed click — by
  design (known imprecision).

## Damage calculator (`src/battle/calc.cpp`)

- **Tera 60-BP floor exemption rules** differ slightly from the sim's (bp
  0/150 callbacks only) — by design, LOW.
- **Paralysis is applied after the speed chain** instead of before (±1 on
  ties) — by design, LOW.
- **HP EV step-down** on Stealth-Rock-weak mons (3.7% of sets, ±1-2 HP) is
  deliberately skipped in `estimateRandbatsStats` — by design.
- **KO-straddle conditional-mean arms** in the stochastic solver remain a
  continuous approximation of the 16-roll discrete distribution (only the
  boundary case was fixed) — by design.

## Endgame solvers and MCTS (`endgame.cpp`, `mcts.cpp`)

- The chance-free gate refuses every new chance source (contact / on-hit
  status abilities, Fickle Beam, chance-gated self boosts, Dire Claw / Tri
  Attack via `secondaryChance`); the residual-phase chances (Harvest 50%,
  Shed Skin 1/3) are not click chances and only exist in sampled mode.
- The MCTS child key carries a legality fingerprint (`mcts::legalityKey`)
  and the sim resolves any lock-forbidden click as the locked move
  (`search_internal.h lockedClick`), so an out-of-date action list cannot
  execute an illegal move.
- **The endgame pass is additive to the MCTS budget** (a declined sheet
  then runs the full MCTS, up to ~7.5 s per decision under the server's
  timer) — by design, documented.
- **Below the root both sides are independent bandits**; the RM+
  equilibrium exists only at the root; each world is determinized (the
  opponent is assumed to know the sampled hidden info) — open
  (architecture Phase 3b, Step 7).
- **4-6-mon cleanups** (a healthy fast attacker vs a crippled table) are
  outside both solvers' scope and were priced ~1.0 in the mined collapses —
  open (docs/internal/longgame-mining-2026-08-18.md mechanisms 2-4; the fix26
  census-side attempt was nulled).

## Battle state and protocol (`src/battle/battle_state.*`, request, manager)

- **Their pending Wish / Future Sight** are invisible to the root (no
  protocol line carries the timer) — by design.
- **`-prepare` / `-mustrecharge` volatiles** are tracked only as far as
  the recharge timer (Step 3A); the semi-invulnerable state is not — by
  design.
- **`|sentchoice|` on reconnect** is ignored → a duplicate 6 s search on
  the re-delivered request (harmless) — by design.
- **Reconnect restore grace**: after a re-login every room live at the
  drop gets a `/join`; one that stays silent 20 s is abandoned (aborted,
  not counted) even if the server-side battle is still ticking — the
  refill to `concurrent_battles` matters more than a game the timer is
  already forfeiting. Fixed round 2 (2026-08-29): before, the un-answered
  rooms stayed "live" forever and the ladder search never resumed.
- **Inactivity timer**: nothing in the bot reads the battle clock; keep
  `search_time_ms` well under 10 s — open.
- **Pressure ledger** charges Sticky Web 2 PP (server: 1); a Sleep Talk
  callee under Pressure is under-charged by 1 — by design, LOW.
- **Struggle ⇒ all-moves-unselectable inference** — by design, deferred:
  near-worthless without a Struggle model in the sim.
- **`familyKey` truncates hyphenated species** ("Chien-Pao" → "chien") — no
  current collision in randbats; cosmetic fragility — open (cheap).
- **login.cpp's guest path hardcodes the action URL** (ignores
  `cfg.login_url`) — by design; irrelevant to production (guest accounts,
  default URL).
- **Data drift**: the sets file is refreshed by hand with
  `tools/data/update_data.py`; the bot warns at >45 days — open.
  `typechart.json` is hand-written, not fetched (correct today).

## Opponent model (`src/battle/opponent_model.*`, `smart_agent_worlds.cpp`)

- **Item draw is uniform over the role's list** (the generator's `getItem`
  chain is deterministic given moves/ability; `role.items` IS complete, the
  within-list weighting is open); the **tera draw is uniform** (as the
  generator's) — open (small; the sampler validation names it).
- **Damage observations never reweight worlds** (observed delta vs the
  calc's roll band would separate Band / Specs / LO / Eviolite / AV from
  one hit); **turn order is thrown away** unless the narrow Scarf pattern
  matches; click history reweights only through the `worldWeight` — open
  (architecture Phase 2a `OpponentBelief`, Step 7).
- **Opponent tera exists only in world 0, Zoroark only in world 1** — by
  design until the shared information-set tree (Phase 3b).
- **Zoroark**: the displayed level is copied, so detection is only via
  damage / effectiveness discrepancies; the Illusion world keeps the
  disguise species on the bench — by design.
- **Reverse damage-calc set filtering** and **min/max speed bounds from
  every turn-order observation** — open (same Phase 2a item).
- The **live `OpponentProfile` reaches the search only through PUCT's
  prior** — not sampling, not solvers, not eval — open (Phase 2).

## Agent (`src/bot/agent/`)

- **Priority-finisher shortcut** applies none of the gKO path's accuracy /
  tera guards (it has the Substitute / sleep / Ditto / priority-vs-lethal
  guards). Possibly a deliberate last-gasp gamble (it fires only when
  slower and about to be KO'd) — open, gated by `gate_priority_finisher`.
- **The evaluator's no-progress / setup-race / free-setup terms are
  one-sided** (charged against us only) — by design; a symmetric version is
  a strength experiment that needs a pool leg.
- **Leads are not discounted for hidden mons + banked tera**; **opponent
  boost accumulation while we are ahead** is not priced harder — open
  (long-game mechanisms 2-3; each wants its own pre-registered pool leg).
- **The heuristic layer has never been A/B'd off**: `gate_gko`,
  `gate_finish_rule` + `gate_finish_discipline`, `gate_anti_churn` are the
  pre-registered off-experiments (docs/gates.md) — open (Step 7).
- **`choose()` is one 1363-line function** (smart_agent.cpp 655-2017 at
  67ff798); decomposition into stage objects is Step 4's last item — open
  (behaviour-preserving, golden-pinned).
- **Never-ahead grinds** (12% of games at 7.5% WR) are decided in turns
  2-10; no early-game mining has been done — open.
