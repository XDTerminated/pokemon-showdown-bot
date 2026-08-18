# Long-game weakness mining — paired v4 data (2026-08-18)

801 games with outcomes, 245 with 25+ turns; both builds (fix25/fix23) show
the deficit equally, so pooled. Analysis scripts referenced in the session
scratchpad; re-derivable from acctA/acctB out7.txt + decisions.jsonl.

## Headline correction: ~half the "long-game weakness" is a selection artifact

60.5% of our WINS end by opponent forfeit (178) or inactivity (62); ZERO of
our 404 losses do (the bot never concedes). Wins end early, losses run their
full length, so raw length-conditioned WR is contaminated: restricted to
played-out games the gradient is 32.1% (10-24 turns) vs 22.0% (25+) — a
~10pp real effect, not the ~25pp headline. All future long-game metrics must
be position-conditioned, not raw-length-conditioned. No timer/disconnect
losses on our side (0/174 long losses).

## Decomposition of 25+-turn games (n=245, WR 29.0%)

- Never ahead (peak pwin < 0.6): 43% of long games, WR 7.5%, 56% of long
  losses. Misnamed: mean pwin is 0.34 by turn 5; 61% of long losses were
  already < 0.35 pwin by turn 15. These are EARLY-decided games that bleed
  out slowly — the mechanism lives in turns 2-10, separate investigation.
  No churn pathology found (switch rates/no-progress streaks match controls).
- Was ahead (peak >= 0.7): 39% of long games, 45% collapse rate (vs 14% in
  short games — selection caveat: opponents who keep playing at 0.7 down
  self-select for counterplay).

## Collapse anatomy (43 collapses vs 53 held leads)

- Fast: median peak-to-drop 4 turns; 49% within 3.
- Cause flags (overlapping): opponent setup >= +2 in 58% (vs 17% in holds);
  fresh opponent species revealed post-peak 53% (vs 11%); their tera dropped
  post-peak 35%; last-mon cleanup killing >= 2 of ours 23%.
- Peak-state predictors of collapse: hidden opp mons 1.05 vs 0.47, opp tera
  UNSPENT at peak 70% vs 38%, earlier peak (t16 vs t26). Leads formed
  mid-game against hidden mons + banked tera are the ones that die.
- Chance (crits 1.7x, full-para/sleep 3x in collapse windows) is elevated
  but partly endogenous; genuinely luck-dominated collapses ~15% of the 43
  (< 1% of games). Flagged, not folded.

## Flagship eval failure

battle-gen9randombattle-2666603332: pwin 0.99 at turn 25 with a 5-1 alive
lead — but all five mons at sliver HP; the healthy Jolteon killed all five
in five turns, no setup involved. Alive-count lead priced as won; true
position ~0. In 8/10 last-mon sweeps the closer was tera'd. These 4-6-mon
cleanups are outside both endgame solvers' scope.

## Win/loss discriminators at turn 25 (71 W vs 174 L)

- Opponent boostsum 0.44 (W) vs 1.74 (L) — biggest separator; our own
  boostsum 0.94 vs 0.26 (we win long games when WE have the setup wincon).
- Hidden opp mons 0.54 vs 1.13; opp tera spent 63% vs 45%.
- WR by alive-diff at turn 25: +1 mon converts only 41%; even 32%; +2 → 71%.
- Position-conditioned length cost: from an ahead (pwin > 0.65) turn-15
  position, WR 91% if the game ends by 24, 63% if 25-34, 0/8 at 35+.

## Ranked mechanisms (est. all-game impact)

1. Forfeit-asymmetry artifact — reclassifies ~half the headline; not a bot
   weakness. Net it out everywhere.
2. Late opponent setup converts while we are ahead (~4-5% of games): the
   bot neither prevents nor punishes accumulation from a lead.
3. Leads not discounted for opponent OPTIONALITY (~2-3% incremental):
   hidden mons x2 and banked tera x2 at peak in collapses; eval prices a
   material lead vs a half-hidden tera-holding opponent like a revealed one.
4. Multi-mon cleanup misevaluation (~1-1.5%): alive-count lead with
   crippled HP vs one healthy fast attacker reads ~1.0.
5. Chance concentration (< 1% true impact) — don't chase.
6. Never-ahead grinds (12% of games, WR 7.5%) — real but early-game;
   mine turns 2-10 separately.

Implication for the next feature round: the "matchup-structure eval term"
should be shaped as (a) a lead-discount for hidden mons + banked tera,
(b) pricing opponent boost accumulation harder while ahead, and (c)
HP-weighted cleanup vulnerability (can their healthy fast mon run our
crippled table?) — mechanisms 2-4 directly.

## Attempt log

- **fix26 (2026-08-18, NULLED and reverted)**: mechanism 4 via the sweep
  census — uncontested cleanup kills of crippled (<=25% HP) bench mons
  priced at full stake, exempt from the unboosted 0.45 scale. Gauntlet:
  26-34 vs fix25 (p=0.37), 29-31 vs fix23 (p=0.90); pooled conditionals
  went AGAINST it (held-lead@0.7: 83.1% vs opponents' 87.9%; +1-mon@t25:
  64.3% vs 72.7%). No benefit signal anywhere; reverted (git 3b20054,
  binary kept as ab/bin/botFix26.exe for the record). Lesson: the census
  feeds gates beyond the eval (>80 band collapse, sack logic) — inflating
  cleanup fees changes behavior in ways the mined mechanism didn't ask
  for. The mechanism itself (cleanup misevaluation) remains valid and
  unaddressed; the next attempt should price it OUTSIDE the census (e.g.,
  a separate additive term that doesn't move the census-derived gates),
  or at the pwin/gating layer instead of the eval.
