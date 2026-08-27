# Game-state correctness audit — 2026-08-26

Question: is the game state updated correctly at all times, and can the bot
hold conflicting information? Five adversarial readers, one lens each
(protocol → BattleState; Request vs observation + message ordering; the
root import into SimState; simulator invariants; opponent-evidence
consistency), each checked against the vendored Showdown server in
`ab/server/pokemon-showdown/sim` and each confirming suspicions with
throwaway probes linked against `libbot_core.a` (sources in the session
scratchpad: `probe.cpp`, `probe2.cpp`, `simaudit.cpp`, `probe_om2.cpp`,
`wire/`). CONFIRMED = reproduced; PLAUSIBLE = read only. Nothing in the
repo was changed.

## Headline

The state *machinery* is sound: message ordering is correct (the server
flushes the turn log before `|request|` — verified on the wire and on
5,229/5,237 live first decisions), the request-vs-observation split cannot
disagree because our side is taken from the request alone, reconnect
resets everything, snapshots are copies, no cross-room shared state. The
defects are in the **semantics** written into the state and in the
**import** into the search. Three of them are large enough to change
values in common lines:

1. **The pessimistic-item guess choice-locks the opponent in every world.**
2. **Substitute, recoil/drain, and residual-KO bookkeeping are wrong in
   the simulator** (three independent HIGH bugs).
3. **Contradictory evidence collapses a mon to "its revealed moves and
   nothing else"** instead of relaxing the filter.

## HIGH

**S1. Pessimistic item ⇒ phantom Choice lock (root import).** CONFIRMED.
`smart_agent.cpp` ~L1139-1146 gives an unknown-item attacker
`choiceband`/`choicespecs`/`lifeorb` for damage pessimism; L1193 then sets
`choiceLock = lastMove` whenever `isChoiceItem(c.item)`; `sampleWorld`
never overwrites a non-empty item (worlds.cpp L36) and copies the lock. So
after any attacker's *first click*, all K worlds allow it exactly one move
until it switches — no Swords Dance, no coverage. Probe: Chien-Pao clicks
Icicle Crash → `legalMoveRows=1` in worlds 0-3 even in worlds that sampled
its Setup role. 181/509 species carry a Choice role, 111 also a setup role.
Fix: derive `choiceLock` only from a *revealed* Choice item (`mon.item`),
never from the pessimistic guess; or make the pessimism world-local.

**S2. Substitute is a flag, damage overflows through it.** CONFIRMED.
`search_sim.cpp:700-706` absorbs 25 and passes the rest to HP; the server
caps damage at the sub's HP (`moves.ts` substitute) and the sub has HP.
A 50% hit into a sub at 30% HP leaves 5% in the sim, 30% + broken sub on
the server; small hits never break a sub. Both exact solvers were written
to match (`endgame.cpp:216, 410` use `hp + 25`), so they call KOs the game
cannot produce. Substitute is in ~8% of sets and is a common ≤3-mon endgame
line — exactly where the solvers preempt with "honest" 0/1.

**S3. Recoil/drain computed on unclipped damage.** CONFIRMED.
`search_sim.cpp:714-715, 756-763`: recoil uses raw `dmg`, not
`min(dmg, targetHp)`; server clips (`pokemon.ts damage()`). Brave Bird 90%
roll into a 10% target: attacker at 71% in the sim, ~97% on the server.
Every Brave Bird / Flare Blitz / Head Smash / Wave Crash finisher is
over-charged; drain over-heals symmetrically. Wrong terminals in the exact
solvers (which branch the damage then run this).

**S4. Residual KO is not a faint; heals revive.** CONFIRMED.
`endOfTurn` ~L1084-1105: sand chips to `max(0, hp-6)` then Leftovers /
Grassy / Black Sludge / Ice Body / Poison Heal add back with no `fainted()`
check (server skips residuals once fainted). Leftovers Blissey at 6% in
sand ends every turn at 6% — a perpetual-motion wall in the ≤3-mon
endgames the solvers own. Same for Black Sludge + Ice Body, Dry Skin in sun
+ Leftovers.

**S5. Contradictory evidence collapses the mon.** CONFIRMED.
`roleCompatible` is a hard AND; when no role survives, `predictSet`
(~L217-221) and `sampleRevealedSet` (~L265-268) fall back to *revealed
moves only*, empty ability list, empty tera. Garchomp with a Frisked
Leftovers (not in any role) → `moves=1, abilities=0`; with zero revealed
moves → `moves=0`. The root and every world then model a one-move mon with
no ability worst case and no threat flags. Reachable via: stale data file,
Magician/Pickpocket writing our stolen item as their `originalItem` (S14),
a wrong Scarf read (S12), a transformed Ditto's announced ability (S8).
Fix: relax constraints in order (item → ability → tera) before giving up;
never emit fewer than the species' role-union moves.

## MEDIUM

**S6. Consumed/knocked-off item re-pinned as held, and every item effect
keys on the string.** CONFIRMED. `opponentCombatant` L86-92 pins
`possibleItems[0]` when `mon.item` is empty without checking `lastItem`;
`predictSet`'s Boots branch does the same. Result `item='choicescarf',
itemGone=true` after Knock Off: `effectiveSpeed` 270 vs 180 (1.5× speed on
an itemless mon), still choice-locked; popped Booster re-consumed on every
sim re-entry and `boosterActivated` set on any re-entry (L95). Consumers
in calc/sim (Band/Specs/Scarf/Balloon/Booster/Leftovers/Boots/Sash) never
consult `itemGone`. Fix: gate the pins on `lastItem.empty()`; clear
`c.item` when `itemGone`.

**S7. Our Transformed Ditto priced with Ditto's stats.** CONFIRMED. The
request sends `baseStoredStats` (`pokemon.ts:1165-1171`, never updated by
`transformInto`); `ourCombatant` copies them. Our Imposter Ditto is
priced at ~48-base stats with Normal typing. Opponent-side transform is
handled; ours is not. ~1 in 85 games.

**S8. Transformed Ditto's announced ability filed as Ditto's.** CONFIRMED.
`|-ability|p2a: Ditto|Intimidate|boost` (or Pressure/Drought via `[of]`)
after Imposter writes `mon->ability` with no `transformedInto` guard
(the `move` handler has one) → Ditto's only role is incompatible → S5
collapse, Scarf pin lost for the rest of the game. Pressure/Intimidate/
weather setters on our side make this common in Ditto games.

**S9. Zoroark world violates species clause / ignores disproof.**
CONFIRMED. `worlds.cpp` ~L52-70: revealed check is by exact forme (a
revealed Zoroark-Hisui still yields a Unova Zoroark world — the generator
allows one per family); the "no role fits" gate only fires when moves were
revealed, so a revealed Rough Skin or a Frisked Rocky Helmet still builds
the Zoroark world; the real active is dropped from the team. 1/8 of the
budget on an impossible team.

**S10. `|drag|` neither resets the stay streak nor their `turnsOnField`.**
CONFIRMED. `handleOpponentSwitch` logs only `switch`; the streak loop
(`smart_agent.cpp:1230-1245`) walks back to the last switch record, so a
Roar'd-in mon inherits the departed mon's streak → the fix15 stay-streak
multiplier (the largest validated gain) is applied at the wrong index
exactly after we phaze, and Fake Out is illegal for the arrival. `|cant|`
turns also don't advance the streak (definitional drift vs the measured
table).

**S11. Self-boosts of damaging moves apply on miss and through Protect.**
CONFIRMED. `search_sim.cpp:847-852` gates only on `actChance >= 0.5`.
Draco Meteor into Protect: target 100%, attacker −2 SpA; 39/39 sampled
misses still dropped. Close Combat / Superpower / Leaf Storm into Protect
likewise; Throat Spray fires on a miss. Systematically over-values the
Protect row.

**S12. Scarf inference writes `item` directly, bypassing `noteItem`.**
CONFIRMED. `battle_manager.cpp:483` sets `opp->item` — `originalItem`
stays empty, and the lock at S1 fires with full confidence on an
inference. No terrain guard (Grassy Glide / Quark Drive) — saved today
only by item lists. Also: `predictSet` applies the Choice lock to a
**benched** mon (no `mon.active` check; the outgoing mon's `lastMove` is
never cleared) → a Scarf pivot's bench model collapses to its last move.

**S13. Boots pinned on ungrounded mons over Spikes-only hazards.**
CONFIRMED. `enteredWithHazards` is set for SR *or* Spikes; `predictSet`
pins Boots for any unchipped arrival with Boots in the pool and no Magic
Guard — Flying/Levitate/Balloon not considered. Tornadus-T {AV, Specs,
Boots} → modeled as Boots, Specs pessimism dropped.

**S14. Stolen item recorded as their generated item.** CONFIRMED.
`|-item|...|[from] ability: Magician|[of] p1a` → `noteItem` sets their
`originalItem` to OUR item → S5 collapse. Narrow today (Hoopa, Weavile
only when itemless), latent.

**S15. `maybeTrapped` ORed into `trapped`.** CONFIRMED. `request.cpp:32`.
The server reports `maybeTrapped` to every non-Shadow-Tag foe of
Gothitelle/Wobbuffet, every grounded foe of Dugtrio — including Ghosts,
which cannot be trapped. The bot then deletes every switch row and may
report "forced: only move". Fix: treat as "allowed, may be refused"
(the manager already handles the `[Unavailable choice]` re-request), or
ignore for Ghost-types.

**S16. Our type changes never tracked.** CONFIRMED. `typechange` is parsed
for the opponent only; our Protean/Libero/Soak mon imports with dex types
and `proteanUsed=false`, so the sim re-fires Protean (once per switch-in in
gen 9) on our next click. Meowscarada/Greninja/Cinderace.

**S17. The active's filtered move list follows it to the bench.**
CONFIRMED. Root active gets the pre-filtered `evals` (L892); after a
simulated switch-out and back in, a Scarf-locked mon still has one move
(`choiceLock=''` but `moves=[shadowball]`). The search cannot value
"switch to reset the lock"; a re-entering Fake Out user has no Fake Out.

**S18. Observable counters imported as 0.** CONFIRMED.
`toxCounter` (3 ticks served → next tick priced 6.25% not 25%),
`sleepTurns` (their Rest → 45% act chance and wakes on acting, instead of
exactly 2 lost turns; `[from] move: Rest` is in the log), their
`tauntTurns`/`yawnTurns`/`saltCure`/`mustRecharge` never tracked (after we
Taunt them the search still fears Recover; after they Yawn us it doesn't
know we sleep). Field/side durations all 0 = permanent (Tailwind with one
turn left survives 6 simulated turns; sand chips every leaf forever); Trick
Room hard-coded 3. All of these have known start turns in the log.

**S19. Taunt/Encore one turn short when the target already moved.**
CONFIRMED. Server `duration++` when the target has moved this turn; the sim
always sets 3 and ticks the same turn → slower Taunt/Encore under-priced
by a third.

**S20. MCTS scores a simultaneous last-mon double KO as a LOSS.**
CONFIRMED (read). `mcts.cpp:144-145, 162-165` tests `!sideAlive(us)` first
→ 0.0; both solvers return 0.5; the server ties. Explosion / recoil /
Life Orb trades of last mons are valued 0.

**S21. Imposter transform persists across switch-out in the sim.**
CONFIRMED. `entryEffects` overwrites in place; `leaveField` restores
nothing; the copied ability then prevents re-transform. (The ROOT rule
"don't resample a transformed mon" is correct; the in-sim re-entry is not.)

**S22. Hazard moves fail when the foe's active is fainted.** CONFIRMED
(read). `applyMove:261` refuses any non-self/ally move into a fainted
defender; hazards are `foeSide`, which `dex.cpp:120-122` does not class as
self/ally. Deletes the free hazard turn after their self-KO.

## LOW

- EV-mode speed ties are us-first everywhere except the 1v1 solver
  (biased in our favour; sampled mode coin-flips).
- `procs()` ignores accuracy in EV mode (100% secondaries on <100%-acc
  moves apply fully); forced-mode `blocked` skips Protean; a para'd
  Protect user is act-rolled twice (25% of blocks lose the chain).
- Baton Pass overwrites the Sticky Web drop; passes only boosts + sub
  (server also passes Leech Seed, Aqua Ring, Ingrain, Curse, Perish, Focus
  Energy, Magnet Rise).
- Booster Energy consumed on entry even under active sun/terrain.
- Wish before weather in `endOfTurn` (a ≤6% mon in sand with Wish pending
  survives in the sim); all our residuals before all theirs.
- `hpUncertainty` never resets (not even on a hard Recover to 100), so the
  chance-free gate degrades to the sigmoid leaf after ~4 smeared hits.
- MCTS `ChildKey` (actives only) lets a node's frozen action list execute
  a now-illegal move (Choice lock present vs knocked off, Encore landed vs
  fizzled) because `applyMove` doesn't enforce locks.
- `-invertboost` / `-swapboost` / `-copyboost` ignored (0 randbats roles
  today); their `|cant|` with a move name drops a reveal and a `nopp`
  proof; our `detailschange` ignored (Terapagos-Terastal → Ditto copies
  450-BST Terapagos); `typechange` without a types arg parses the tag as
  a type; Destiny Bond, `-prepare`, `-mustrecharge` untracked; Sleep Talk
  callee becomes `lastMove`; `lastMove` survives a `|cant|` (next Protect
  priced 1/3 instead of certain); their pending Wish/FS invisible.
- Pressure ledger charges Sticky Web 2 PP (server: 1; SR/Spikes/TSpikes
  are right); Sleep Talk callee under Pressure under-charged by 1.
- Population pivot/setup rates were measured before `called` records
  existed, so the live denominator is smaller → every opponent reads
  slightly "pivots more than average". Re-measure from decisions.jsonl.
- Reconnect: `|sentchoice|` ignored → a duplicate 6 s search on the
  re-delivered request (harmless). Watchdog resend on a `cantUndo` turn
  draws a `default` the server ignores. Comment at
  `battle_manager.cpp:314-318` about the re-sent request keeping its rqid
  is wrong (it gets a new one; logic unaffected).
- Data file (2026-08-01) matches live pkmn exactly except 6 levels;
  nothing runs `update-data.ps1` and nothing checks age — and drift's
  failure mode is S5.

## Verified correct (so it is not re-audited)

Message ordering (log → request; forced switch after `|faint|`; double KO;
mid-turn U-turn requests); request as sole our-side source (HP/status/
item/ability/tera/PP/moves incl. Transform); rqid gating, `[Invalid
choice]`/`[Unavailable choice]` handling, no stranding path; per-room
agents, snapshot copies, thread-local memos; `reset()` on re-join;
nickname keying (randbats names every mon its base species, one per
family); `[from]`/`[of]` harvesting rules for ability/item reveals; Trick
in both directions, Knock Off → Trick → Recycle sequences; Heal Bell and
Revival Blessing on bench idents; Illusion `|replace|` migration and
snapshot restore; Shed Tail / Baton Pass / U-turn switch semantics;
Natural Cure; Frisk both ways; Court Change; Toxic Spikes absorb; hazard →
Booster → Imposter → ability entry order; Speed Boost / Fake Out turn
counting; Rest/Yawn/Wish/Future Sight/weather/terrain/Tailwind/screen
timers *inside* the sim; Protect stall counter; Sucker Punch legality;
Choice/Encore/Taunt/recharge legality in `legalActions`; `hashSide`
coverage; PP max `pp*8/5`; Struggle/callee/continuation PP rules.

## Fix order (each one is mutation-testable with the probes)

1. S1 (choice lock only from a revealed item) + S12 (Scarf read through
   `noteItem`; `predictSet` lock gated on `mon.active`) — smallest diff,
   largest distortion.
2. S3 (clip recoil/drain), S4 (`if fainted() return` between residual
   damage and heals), S11 (gate self-boosts/Throat Spray on hit &&
   !blocked), S20 (test `themDead` first, 0.5 on both), S22 (`foeSide`
   flag) — one-liners in the sim.
3. S2 (track sub HP; fix both solvers' `hp + 25`), S19 (Taunt/Encore 4
   when the target already moved), S21 (snapshot/restore on transform).
4. S5 (relax-then-fallback in `predictSet`/`sampleRevealedSet`), S6
   (gate pins on `lastItem.empty()`; clear `c.item` when `itemGone`), S8
   (transform guard on `-ability`/harvest), S9 (family-key Zoroark check
   + any-role gate + keep the disguise on the bench), S13 (grounding in
   the Boots pin), S14 (`[from] Magician|Pickpocket` exclusion).
5. S10 (log `|drag|` as a `called` record; count `|cant|` turns), S15
   (`maybeTrapped` ≠ `trapped`), S16 (our `typesOverride`), S17 (restore
   the full move list on the bench copy), S7 (rebuild our Ditto's stats
   from the copied species), S18 (count durations and counters in
   `BattleState` — this is Phase 0d of the architecture review).
6. The LOW list opportunistically.

Gate: all 9 suites + a pool leg; S1/S2/S3/S4 together are a behaviour
change on the order of the audit round and want the paired protocol.
