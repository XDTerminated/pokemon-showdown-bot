# Randbats generation rules — opponent-modeling deltas (Smogon threads 3712694 + 3721211)

Ranked facts not yet exploited (feeds round-2 opponent modeling):

1. **Tera↔move joint constraint**: every role except Bulky Support always carries an attack of its tera type (if one exists in the pool). Revealed tera → pin a matching attack; known 4 moves → eliminate tera types whose matching attack is absent.
2. **Role-forced moves in pools >4**: setup roles always include the setup move; bulky roles always include recovery if in pool; Wallbreaker forces STAB priority; AV Pivot forces Volt Switch/U-turn; Tera Blast role always runs Tera Blast; all roles except Bulky Support have ≥2 attacks. → `guaranteedMoves` must NOT be cleared for pool>4 roles (`predictSet` in src/battle/opponent_model.cpp clears them whenever any surviving role has a pool larger than 4 — over-conservative); apply these per-role enforcement rules instead.
3. **Setup and hazards incompatible in one set** (unless pool too small): revealed setup move deletes SR/Spikes from that mon's samples, and vice versa.
4. **Max one Tera Blast user per team** → cross-mon role filter once one is revealed.
5. **Fast Support item coupling**: Life Orb ⇔ ≥3 attacks; Leftovers ⇔ ≤2 attacks; **Focus Sash if lead slot**. Reverse-infer moveset shape from item and vice versa.
6. **Species clause spans sisters** (Chansey/Blissey etc.): revealed one removes the other from unrevealed prior.
7. **Bulky Support enforces Defog/Rapid Spin only if team lacks it** → first revealed remover lowers later removal probability.
8. **Intrepid Sword/Dauntless Shield users never generate in the lead slot.**
9. **≤4 mons weak to Freeze-Dry per team** (extra sampler constraint).
10. **Ability priors uniform within role**, plus move⇒ability enforcement table (e.g. Toucannon Bullet Seed ⇒ Skill Link).
11. **Generation order** species→role→tera→moves→ability→item: sample jointly in this order, not independently.
12. **Role choice uniform** among roles (except Tera Blast exclusion) — confirms uniform prior.
13. **Levels recalibrated quarterly** at ≥1500 Elo, 50% target → refresh gen9randombattle.json quarterly; level = strength signal.

Corrections to current assumptions:
- **4×-weakness cap is per-type** ("no more than 1 sharing a 4× weakness"), not "max 1 double-weak on a team" (`docs/internal/archive/strategy.md` said the latter; annotated there).
- **Zoroark copies displayed LEVEL** (can't detect by level); Zoroark formes never generate in slot 6, and Illusion mimics the LAST party slot → heuristic: displayed species may be the last unrevealed teammate; detect via damage/effectiveness discrepancies only.

Confirmed correct: 85 EV/31 IV/neutral (0-Atk special, 0-Spe TR sets), one level per species, ≤2 per type, ≤3 weak per type, one SR + one Web setter per team, item chains.
