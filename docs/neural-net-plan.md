# Neural network plan

Status 2027-01-01: stage 2 did not pass (results below); nothing ships. The hand-tuned search has stopped
improving (docs/gates.md): 3x the thinking gave 203-195, and none of 16 search
and scoring variants beat the default.

## What earlier attempts say

- Learned evaluations have looked better offline and won nothing: leaf
  distillation (R² 0.935, no gain), and `gate_plan_eval` (log loss 0.5134
  against 0.5240, 498-494).
- A small nonlinear net on the current 50 summary features, 12,000 games:
  held-out log loss 0.4962 against 0.4963 for the linear fit, then it overfits.
  (Not comparable with the two figures above: that split and row weighting differ.)
  Summary features and this amount of data are the limit, not the model shape.
- A human-move prior with better accuracy cost 46 Elo.

So offline scores only decide what is worth playing. Games decide what ships.

## Stages

1. **Data.** `selfplay` writes the full state each turn: every Pokemon's
   species, types, stats, HP, status, boosts, item, ability, moves; field and
   side conditions; the 6x6 best-damage and speed-order matrix; the search's
   root value and move shares; the final result. Target 200,000 games at
   1000 iterations x 4 worlds, one overnight run.
2. **Value network.** One shared encoder per Pokemon, pooled per side, about
   100,000 to 300,000 weights, giving the win chance; swapping sides must flip
   the answer. Trained on the result blended with the search value. Inference
   is plain C++ on the CPU inside the search.
   - To play: beats the linear score on held-out games by at least 0.02 log
     loss, with learning curves at 25k, 50k, 100k and 200k games.
   - To ship: 1000 games at equal TIME per move, at least 53.1% (p < 0.05),
     then a fresh-seed repeat that also wins.
3. **Policy output.** The same network predicts the search's move shares and
   guides our own moves. The human-move model stays for the opponent unless
   the network beats it in games. Same bar to ship.
4. **Loop.** The improved bot generates the next set; retrain; stop after two
   rounds in a row without a win.
5. **Ladder.** At least 200 games, compared by implied strength.

**Stop rule.** If neither of two network sizes passes stage 2 with 200,000
games, stop there. The fallback is a network that plays by itself, trained by
reinforcement learning over far more games, which probably needs a rented GPU
and a decision on spending first.

**Risk.** Self-play teaches the bot to beat itself. The ladder run is the only
check against people.

## Stage 2 results (2027-01-01)

195,000 training games, 5,000 held out. Log loss: linear 0.524, the search's own
value 0.495, small network 0.478, medium 0.478. Small network by training games:
22,500 0.495, 45,000 0.488, 90,000 0.482, 195,000 0.478.

1000 games each against the default bot, the network's wins first:

| Network | Equal time (300 ms, 16 worlds) | Equal iterations (2000 x 8 worlds) |
|---|---|---|
| small (16/48/32) | 517-476, 52.1% | 569-430, 57.0% |
| medium (24/96/64) | 526-470, 52.8% | 538-460, 53.9% |

Sizes are embedding / encoder / head. Neither reached
53.1% at equal time. The equal-iterations runs were a diagnostic, not the test:
the scoring is better, and the slower search gives most of it back at 300 ms.
