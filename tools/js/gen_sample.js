// gen_sample.js — sample the VENDORED gen9randombattle generator (the ground
// truth for every set the opponent can be running) and write
//
//   1. a per-(species, role) list of concrete sets (moves / ability / item /
//      tera / level / lead) — the oracle tools/cpp/sampler_check.cpp measures the
//      bot's opponent-model sampler against (docs/internal/sampler-validation-*.md);
//   2. data/gen9_role_abilities.json — the empirical per-role ability
//      frequencies the dex loads for every role that lists more than one
//      ability (getAbility in teams.ts is a moves x team-details rule chain;
//      its marginal per role is what the world sampler needs, and a table
//      carries no porting risk).
//
//   node tools/js/gen_sample.js <teams> <sample.json> [<role_abilities.json>]
//
// Runs read-only against local/server/pokemon-showdown/dist (build the server
// first). 30000 teams take ~1-2 minutes.
const path = require('path');
const fs = require('fs');
// GEN_SERVER overrides the server checkout.
const root = process.env.GEN_SERVER ||
  path.resolve(__dirname, '../../local/server/pokemon-showdown');
const { Teams, Dex } = require(root + '/dist/sim');

const N = parseInt(process.argv[2] || '30000', 10);
const outSample = process.argv[3];
const outAbilities = process.argv[4];
if (!outSample) {
  console.error('usage: node tools/js/gen_sample.js <teams> <sample.json> [<role_abilities.json>]');
  process.exit(2);
}

const dex = Dex.forFormat('gen9randombattle');
const gen = Teams.getGenerator('gen9randombattle', [7, 3, 1, 9]);
const sets = {};   // speciesId -> role -> [{m, a, i, t, l, lead}]
const abil = {};   // speciesId -> role -> {ability: count}
let teams = 0;
for (let n = 0; n < N; n++) {
  const team = gen.getTeam();
  teams++;
  team.forEach((set, idx) => {
    const sid = dex.species.get(set.species).id;
    const role = set.role;
    const bySpecies = (sets[sid] = sets[sid] || {});
    const list = (bySpecies[role] = bySpecies[role] || []);
    list.push({
      m: set.moves.slice().sort(),
      a: set.ability,
      i: set.item || '',
      t: set.teraType,
      l: set.level,
      lead: idx === 0 ? 1 : 0,
    });
    const ab = (abil[sid] = abil[sid] || {});
    const ar = (ab[role] = ab[role] || {});
    ar[set.ability] = (ar[set.ability] || 0) + 1;
  });
}
fs.writeFileSync(outSample, JSON.stringify({ teams, sets }));
console.log(`wrote ${outSample}: ${teams} teams`);

if (outAbilities) {
  // Only roles whose data lists more than one ability need a table; the
  // rest are deterministic. Keyed the way the dex keys roles: species id,
  // then the role name (duplicate role names within a species are merged —
  // the sample cannot tell two same-named sets apart).
  const table = {};
  let roles = 0;
  for (const sid of Object.keys(abil).sort()) {
    for (const role of Object.keys(abil[sid]).sort()) {
      const counts = abil[sid][role];
      if (Object.keys(counts).length < 2) continue;
      const total = Object.values(counts).reduce((a, b) => a + b, 0);
      const probs = {};
      for (const a of Object.keys(counts).sort()) probs[a] = +(counts[a] / total).toFixed(4);
      (table[sid] = table[sid] || {})[role] = probs;
      roles++;
    }
  }
  fs.writeFileSync(outAbilities, JSON.stringify(table, null, 1) + '\n');
  console.log(`wrote ${outAbilities}: ${roles} species-roles with >1 ability observed`);
}
