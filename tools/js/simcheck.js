// simcheck.js — server-derived damage vectors for tests/calc_test.cpp.
//
// Boots the VENDORED Showdown sim (local/server/pokemon-showdown, built to dist/)
// and prints the min/max damage of chosen matchups with the roll pinned to 85
// and 100, crits disabled and every other chance event forced to succeed:
// gen9customgame, L80 unless stated, 85 EV / 31 IV / neutral nature — the
// randbats spread. The numbers in the "step1/calc" block of calc_test.cpp and
// the M2/M3/M4 findings of docs/internal/mechanics-audit-2026-08-26.md come from here.
//
//   node tools/js/simcheck.js            (from the repo root; needs local/server)
//   VERBOSE=1 node tools/js/simcheck.js  (also dumps the last log lines per case)
//
// Numbers the sim prints are clipped at the target's max HP when the hit KOs
// (Chien-Pao 259, Abomasnow 275): the calc's raw max is >= those.
const path = require('path').resolve(__dirname, '../../local/server/pokemon-showdown/dist/sim');
const { Battle } = require(path);

function mon(species, opts = {}) {
  return Object.assign({
    name: species, species, item: '', ability: '', moves: ['splash'],
    nature: 'Hardy', level: 80,
    evs: { hp: 85, atk: 85, def: 85, spa: 85, spd: 85, spe: 85 },
    ivs: { hp: 31, atk: 31, def: 31, spa: 31, spd: 31, spe: 31 },
  }, opts);
}

function runOnce(atk, def, move, roll, setup, tera, defMove) {
  const b = new Battle({ formatid: 'gen9customgame', seed: [1, 2, 3, 4] });
  b.randomizer = (base) => b.trunc(b.trunc(base * roll) / 100);
  b.randomChance = (n, d) => { if (d === 24) return false; if (d === 100) return n >= 90; return true; };
  b.random = (m, n) => (m === undefined ? 0 : (n === undefined ? 0 : m));
  b.setPlayer('p1', { team: [mon(atk.species, Object.assign({ moves: [move] }, atk))] });
  b.setPlayer('p2', { team: [mon(def.species, Object.assign(defMove ? { moves: [defMove] } : {}, def))] });
  if (b.p1.requestState === 'teampreview') b.makeChoices('team 1', 'team 1');
  if (setup) setup(b);
  const before = b.p2.pokemon[0].hp;
  const maxhp = b.p2.pokemon[0].maxhp;
  b.makeChoices('move 1' + (tera ? ' terastallize' : ''), 'move 1');
  const after = b.p2.pokemon[0].hp;
  const log = b.log.slice(-40).join('\n');
  const hits = (log.match(/\|-damage\|p2a/g) || []).length;
  const crit = /-crit\|p2a/.test(log);
  return { dmg: before - after, maxhp, hits, crit, log };
}

function check(label, atk, def, move, setup, tera, defMove) {
  const lo = runOnce(atk, def, move, 85, setup, tera, defMove);
  const hi = runOnce(atk, def, move, 100, setup, tera, defMove);
  console.log(`${label}\n   sim min=${lo.dmg} max=${hi.dmg} (maxhp ${lo.maxhp}, hits ${lo.hits}/${hi.hits}${lo.crit || hi.crit ? ' CRIT' : ''})`);
  if (process.env.VERBOSE) console.log(hi.log);
}

const brn = (side) => (b) => b[side].pokemon[0].setStatus('brn');
const G = { species: 'Garchomp', ability: 'Rough Skin' };
const PEX = { species: 'Toxapex', ability: 'Regenerator' };

// --- M2 Body Press: user's Def + Def stages, then the USER's Atk chain ---
check('2a Corviknight Body Press vs Garchomp', { species: 'Corviknight', ability: 'Pressure' }, G, 'bodypress');
check('2b Corviknight@Choice Band Body Press vs Garchomp', { species: 'Corviknight', ability: 'Pressure', item: 'Choice Band' }, G, 'bodypress');
check('2c Persian-Alola (Fur Coat) Body Press vs Garchomp', { species: 'Persian-Alola', ability: 'Fur Coat' }, G, 'bodypress');
check('2c2 Persian-Alola (Technician) Body Press vs Garchomp', { species: 'Persian-Alola', ability: 'Technician' }, G, 'bodypress');
check('2d Dusclops@Eviolite Body Press vs Garchomp', { species: 'Dusclops', ability: 'Pressure', item: 'Eviolite' }, G, 'bodypress');
check('2d2 Dusclops Body Press vs Garchomp', { species: 'Dusclops', ability: 'Pressure' }, G, 'bodypress');
check('2e Corviknight Body Press vs Chien-Pao (Sword of Ruin)', { species: 'Corviknight', ability: 'Pressure' }, { species: 'Chien-Pao', ability: 'Sword of Ruin' }, 'bodypress');
check('2e2 Corviknight Body Press vs Chien-Pao (Pressure)', { species: 'Corviknight', ability: 'Pressure' }, { species: 'Chien-Pao', ability: 'Pressure' }, 'bodypress');
check('2f Corviknight (Guts, brn) Body Press vs Garchomp', { species: 'Corviknight', ability: 'Guts' }, G, 'bodypress', brn('p1'));
check('2g Corviknight (Huge Power) Body Press vs Garchomp', { species: 'Corviknight', ability: 'Huge Power' }, G, 'bodypress');
check('2h Corviknight Body Press vs Garchomp, user -1 Def', { species: 'Corviknight', ability: 'Pressure' }, G, 'bodypress', (b) => b.p1.pokemon[0].boostBy({ def: -1 }));
check('2i Corviknight Body Press vs Garchomp, user +1 Atk', { species: 'Corviknight', ability: 'Pressure' }, G, 'bodypress', (b) => b.p1.pokemon[0].boostBy({ atk: 1 }));
check('2j Corviknight Body Press vs Wo-Chien (Tablets of Ruin)', { species: 'Corviknight', ability: 'Pressure' }, { species: 'Wo-Chien', ability: 'Tablets of Ruin' }, 'bodypress');
check('2k Avalugg Body Press vs Garchomp in snow', { species: 'Avalugg', ability: 'Sturdy' }, G, 'bodypress', (b) => b.field.setWeather('snowscape', b.p1.pokemon[0]));
check('2k2 Avalugg Body Press vs Garchomp no weather', { species: 'Avalugg', ability: 'Sturdy' }, G, 'bodypress');

// --- M3 Foul Play: target's Atk + target's stages, then the USER's chain ---
check('3a Mandibuzz Foul Play vs Garchomp@Choice Band', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Garchomp', ability: 'Rough Skin', item: 'Choice Band' }, 'foulplay');
check('3b Mandibuzz@Choice Band Foul Play vs Garchomp', { species: 'Mandibuzz', ability: 'Overcoat', item: 'Choice Band' }, G, 'foulplay');
check('3c Mandibuzz Foul Play vs Garchomp', { species: 'Mandibuzz', ability: 'Overcoat' }, G, 'foulplay');
check('3d Mandibuzz Foul Play vs Azumarill (Huge Power)', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Azumarill', ability: 'Huge Power' }, 'foulplay');
check('3e Mandibuzz Foul Play vs Conkeldurr (Guts, brn) [hits include the burn tick]', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Conkeldurr', ability: 'Guts' }, 'foulplay', brn('p2'));
check('3e2 Mandibuzz Foul Play vs Conkeldurr (Iron Fist, healthy)', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Conkeldurr', ability: 'Iron Fist' }, 'foulplay');
check('3f Mandibuzz (Huge Power) Foul Play vs Garchomp', { species: 'Mandibuzz', ability: 'Huge Power' }, G, 'foulplay');
check('3g Mandibuzz (brn) Foul Play vs Garchomp', { species: 'Mandibuzz', ability: 'Overcoat' }, G, 'foulplay', brn('p1'));
check('3h Mandibuzz Foul Play vs Clodsire (Water Absorb) +2 Atk', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Clodsire', ability: 'Water Absorb' }, 'foulplay', (b) => b.p2.pokemon[0].boostBy({ atk: 2 }));
check('3h2 Mandibuzz Foul Play vs Clodsire (Water Absorb) +0', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Clodsire', ability: 'Water Absorb' }, 'foulplay');
check('3i Mandibuzz Foul Play vs Clodsire (Unaware) +2 Atk', { species: 'Mandibuzz', ability: 'Overcoat' }, { species: 'Clodsire', ability: 'Unaware' }, 'foulplay', (b) => b.p2.pokemon[0].boostBy({ atk: 2 }));

// --- M4 Mold Breaker class / ignoreAbility moves: breakable abilities only ---
check('4a Excadrill (Mold Breaker) Iron Head vs Wo-Chien (Tablets of Ruin)', { species: 'Excadrill', ability: 'Mold Breaker' }, { species: 'Wo-Chien', ability: 'Tablets of Ruin' }, 'ironhead');
check('4a2 Excadrill (Sand Rush) Iron Head vs Wo-Chien (Tablets of Ruin)', { species: 'Excadrill', ability: 'Sand Rush' }, { species: 'Wo-Chien', ability: 'Tablets of Ruin' }, 'ironhead');
check('4b Excadrill (Mold Breaker) Crunch vs Lunala (Shadow Shield)', { species: 'Excadrill', ability: 'Mold Breaker' }, { species: 'Lunala', ability: 'Shadow Shield' }, 'crunch');
check('4b2 Excadrill (Sand Rush) Crunch vs Lunala (Shadow Shield)', { species: 'Excadrill', ability: 'Sand Rush' }, { species: 'Lunala', ability: 'Shadow Shield' }, 'crunch');
check('4c Excadrill (Mold Breaker) Crunch vs Dragonite (Multiscale)', { species: 'Excadrill', ability: 'Mold Breaker' }, { species: 'Dragonite', ability: 'Multiscale' }, 'crunch');
check('4d Excadrill (Mold Breaker) Iron Head vs Necrozma (Prism Armor)', { species: 'Excadrill', ability: 'Mold Breaker' }, { species: 'Necrozma', ability: 'Prism Armor' }, 'ironhead');
check('4d2 Excadrill (Sand Rush) Iron Head vs Necrozma (Prism Armor)', { species: 'Excadrill', ability: 'Sand Rush' }, { species: 'Necrozma', ability: 'Prism Armor' }, 'ironhead');
check('4e Necrozma-Dusk-Mane Sunsteel Strike vs Dragonite (Multiscale)', { species: 'Necrozma-Dusk-Mane', ability: 'Prism Armor' }, { species: 'Dragonite', ability: 'Multiscale' }, 'sunsteelstrike');
check('4e2 Necrozma-Dusk-Mane Sunsteel Strike vs Dragonite (Inner Focus)', { species: 'Necrozma-Dusk-Mane', ability: 'Prism Armor' }, { species: 'Dragonite', ability: 'Inner Focus' }, 'sunsteelstrike');
check('4e3 Necrozma-Dusk-Mane Iron Head vs Dragonite (Multiscale)', { species: 'Necrozma-Dusk-Mane', ability: 'Prism Armor' }, { species: 'Dragonite', ability: 'Multiscale' }, 'ironhead');
check('4f Lunala Moongeist Beam vs Lunala (Shadow Shield)', { species: 'Lunala', ability: 'Shadow Shield' }, { species: 'Lunala', ability: 'Shadow Shield' }, 'moongeistbeam');
check('4f2 Lunala Moongeist Beam vs Lunala (Pressure)', { species: 'Lunala', ability: 'Shadow Shield' }, { species: 'Lunala', ability: 'Pressure' }, 'moongeistbeam');

// --- Tera Shell / Tera Shift, Ice Face ---
check('5a Garchomp EQ vs Terapagos-Terastal (Tera Shell) full HP', G, { species: 'Terapagos-Terastal', ability: 'Tera Shell' }, 'earthquake');
check('5b Garchomp EQ vs Terapagos-Terastal (Tera Shell) damaged', G, { species: 'Terapagos-Terastal', ability: 'Tera Shell' }, 'earthquake', (b) => { b.p2.pokemon[0].hp -= 1; });
check('5c Garchomp EQ vs Terapagos (Tera Shift -> Terastal)', G, { species: 'Terapagos', ability: 'Tera Shift' }, 'earthquake');
check('5d Garchomp EQ vs Eiscue (Ice Face)', G, { species: 'Eiscue', ability: 'Ice Face' }, 'earthquake');
check('5e Garchomp Draco Meteor vs Eiscue (Ice Face)', G, { species: 'Eiscue', ability: 'Ice Face' }, 'dracometeor');
check('5f Excadrill (Mold Breaker) Iron Head vs Eiscue (Ice Face)', { species: 'Excadrill', ability: 'Mold Breaker' }, { species: 'Eiscue', ability: 'Ice Face' }, 'ironhead');

// --- Punk Rock, Supreme Overlord, Analytic, Sacred Sword, Payback, Avalanche ---
check('6a Toxtricity (Punk Rock) Boomburst vs Garchomp', { species: 'Toxtricity', ability: 'Punk Rock' }, G, 'boomburst');
check('6a2 Toxtricity (Plus) Boomburst vs Garchomp', { species: 'Toxtricity', ability: 'Plus' }, G, 'boomburst');
check('6a3 Toxtricity (Punk Rock)@Choice Specs Boomburst vs Garchomp', { species: 'Toxtricity', ability: 'Punk Rock', item: 'Choice Specs' }, G, 'boomburst');
check('6b Kingambit (Supreme Overlord, 0 fallen) Kowtow Cleave vs Toxapex', { species: 'Kingambit', ability: 'Supreme Overlord' }, PEX, 'kowtowcleave');
check('6b2 Kingambit (Supreme Overlord, 3 fallen) Kowtow Cleave vs Toxapex', { species: 'Kingambit', ability: 'Supreme Overlord' }, PEX, 'kowtowcleave', (b) => { b.p1.pokemon[0].abilityState.fallen = 3; });
check('6b3 Kingambit (Supreme Overlord, 5 fallen) Kowtow Cleave vs Toxapex', { species: 'Kingambit', ability: 'Supreme Overlord' }, PEX, 'kowtowcleave', (b) => { b.p1.pokemon[0].abilityState.fallen = 5; });
check('6c Magnezone (Analytic, moves last) Flash Cannon vs Garchomp', { species: 'Magnezone', ability: 'Analytic' }, G, 'flashcannon');
check('6c2 Magnezone (Magnet Pull) Flash Cannon vs Garchomp', { species: 'Magnezone', ability: 'Magnet Pull' }, G, 'flashcannon');
check('6c3 Magnezone (Analytic, moves FIRST: Garchomp par -6 Spe) Flash Cannon', { species: 'Magnezone', ability: 'Analytic' }, G, 'flashcannon', (b) => { b.p2.pokemon[0].setStatus('par'); b.p2.pokemon[0].boostBy({ spe: -6 }); });
check('6d Gallade Sacred Sword vs Corviknight +2 Def', { species: 'Gallade', ability: 'Sharpness' }, { species: 'Corviknight', ability: 'Pressure' }, 'sacredsword', (b) => b.p2.pokemon[0].boostBy({ def: 2 }));
check('6d2 Gallade Sacred Sword vs Corviknight +0 Def', { species: 'Gallade', ability: 'Sharpness' }, { species: 'Corviknight', ability: 'Pressure' }, 'sacredsword');
check('6d3 Gallade Sacred Sword vs Corviknight -2 Def', { species: 'Gallade', ability: 'Sharpness' }, { species: 'Corviknight', ability: 'Pressure' }, 'sacredsword', (b) => b.p2.pokemon[0].boostBy({ def: -2 }));
check('6e Ursaluna Payback vs Garchomp (Garchomp moves first)', { species: 'Ursaluna', ability: 'Guts' }, G, 'payback');
check('6e2 Ursaluna Payback vs Garchomp (Garchomp slower)', { species: 'Ursaluna', ability: 'Guts' }, G, 'payback', (b) => b.p2.pokemon[0].boostBy({ spe: -6 }));
check('6f Avalugg Avalanche vs Garchomp (Garchomp Tackle first)', { species: 'Avalugg', ability: 'Sturdy' }, G, 'avalanche', null, false, 'tackle');
check('6f2 Avalugg Avalanche vs Garchomp (Garchomp Splash first)', { species: 'Avalugg', ability: 'Sturdy' }, G, 'avalanche');

// --- Protean, Snowscape, tera 60-BP floor ---
check('7a Greninja (Protean) U-turn vs Garchomp', { species: 'Greninja', ability: 'Protean' }, G, 'uturn');
check('7a2 Greninja (Torrent) U-turn vs Garchomp', { species: 'Greninja', ability: 'Torrent' }, G, 'uturn');
check('7b Falinks Close Combat vs Abomasnow in snowscape', { species: 'Falinks', ability: 'Defiant' }, { species: 'Abomasnow', ability: 'Soundproof' }, 'closecombat', (b) => b.field.setWeather('snowscape', b.p1.pokemon[0]));
check('7b2 Falinks Close Combat vs Abomasnow no weather', { species: 'Falinks', ability: 'Defiant' }, { species: 'Abomasnow', ability: 'Soundproof' }, 'closecombat');
check('7c Mr. Mime (Technician) tera Psychic Confusion vs Garchomp [floor is post-chain: 75, not 90]', { species: 'Mr. Mime', ability: 'Technician', teraType: 'Psychic' }, G, 'confusion', null, true);
check('7c2 Mr. Mime (Filter) tera Psychic Confusion vs Garchomp', { species: 'Mr. Mime', ability: 'Filter', teraType: 'Psychic' }, G, 'confusion', null, true);
check('7c3 Mr. Mime (Filter) tera Psychic Psychic vs Garchomp', { species: 'Mr. Mime', ability: 'Filter', teraType: 'Psychic' }, G, 'psychic', null, true);
check('7d Hawlucha@Leftovers tera Flying Acrobatics vs Garchomp', { species: 'Hawlucha', ability: 'Unburden', item: 'Leftovers', teraType: 'Flying' }, G, 'acrobatics', null, true);
check('7d2 Hawlucha@Leftovers tera Fighting Acrobatics vs Garchomp', { species: 'Hawlucha', ability: 'Unburden', item: 'Leftovers', teraType: 'Fighting' }, G, 'acrobatics', null, true);
check('7e Garchomp tera Ground Mud Shot vs Toxapex', { species: 'Garchomp', ability: 'Rough Skin', teraType: 'Ground' }, PEX, 'mudshot', null, true);
check('7e2 Garchomp tera Ground Bulldoze vs Toxapex', { species: 'Garchomp', ability: 'Rough Skin', teraType: 'Ground' }, PEX, 'bulldoze', null, true);
check('7f Espeon tera Psychic Stored Power (+0) vs Garchomp', { species: 'Espeon', ability: 'Magic Bounce', teraType: 'Psychic' }, G, 'storedpower', null, true);
check('7f2 Espeon Stored Power (+0) vs Garchomp, no tera', { species: 'Espeon', ability: 'Magic Bounce', teraType: 'Psychic' }, G, 'storedpower', null, false);
check('7g Garchomp tera Fighting Low Kick vs Toxapex (bp-0 callback: exempt)', { species: 'Garchomp', ability: 'Rough Skin', teraType: 'Fighting' }, PEX, 'lowkick', null, true);
