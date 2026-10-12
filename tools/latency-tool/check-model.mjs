// Gate for prototype.html, NOT testing.
//
// The prototype is a single HTML file with no build step, so nothing here runs a
// browser. This harness extracts the file's two <script> blocks, syntax-checks
// the page shell, and drives the pure Model module the way the page's buttons do:
// every guided scenario, in both roles, asserting that each step is legal exactly
// when the scenario says it is, and that the run ends where the scenario claims.
// A prototype that needs tests is no longer a prototype; this exists because a
// broken button sequence would waste the reviewer's time, nothing more.
//
//   node tools/latency-tool/check-model.mjs
//
// Exit code 0 when every check passes, 1 otherwise.

import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

const here = dirname(fileURLToPath(import.meta.url));
const html = readFileSync(join(here, 'prototype.html'), 'utf8');

const blocks = [...html.matchAll(/<script([^>]*)>([\s\S]*?)<\/script>/g)]
  .map(m => ({ attrs: m[1], code: m[2] }));
const modelBlock = blocks.find(b => /id\s*=\s*"model"/.test(b.attrs));
const pageBlock = blocks.find(b => !/id\s*=\s*"model"/.test(b.attrs));
if (!modelBlock || !pageBlock) fail('could not find both script blocks in prototype.html');

let failures = 0;
function check(name, fn) {
  try { fn(); console.log('  [PASS] ' + name); }
  catch (e) { failures++; console.log('  [FAIL] ' + name + '\n         ' + e.message); }
}
function fail(msg) { console.log('latency-tool prototype gate\n  [FAIL] ' + msg); process.exit(1); }
function assert(cond, msg) { if (!cond) throw new Error(msg); }

// The page shell may not be *run* here (no DOM), but it must parse.
check('page shell parses as JavaScript', () => { new Function(pageBlock.code); });

// The model must be pure: no DOM, no window, no document.
check('model module references no DOM global', () => {
  for (const bad of ['document', 'window', 'localStorage', 'HTMLElement']) {
    assert(!new RegExp('\\b' + bad + '\\b').test(modelBlock.code), 'model mentions ' + bad);
  }
});

const Model = new Function(modelBlock.code + '\n;return Model;')();

const NOOP_STEPS = new Set(['pair-connected']); // legal for the guest, deliberately does nothing

check('every free-play action is either legal at the start or refused with a reason', () => {
  const s = Model.initial('host');
  for (const [action] of Model.FREE) {
    const why = Model.legal(s, action);
    assert(why === null || (typeof why === 'string' && why.length > 8),
      action + ': legality must be null or an explanatory string, got ' + JSON.stringify(why));
  }
});

check('unknown actions are refused, not thrown', () => {
  const s = Model.initial('host');
  const why = Model.legal(s, 'launch-the-missiles');
  assert(typeof why === 'string' && why.includes('Unknown action'), 'unknown action was not refused');
  const before = s.log.length;
  Model.reduce(s, 'launch-the-missiles');
  assert(s.log.length === before + 1 && s.log[s.log.length - 1].kind === 'refused', 'refusal was not logged');
});

check('the one dangerous line: oneWay applies the offset with the right sign', () => {
  assert(Model.oneWay(38.6, 12.48, 'BtoA').toFixed(2) === '51.08', 'B->A must be delta + offset');
  assert(Model.oneWay(38.6, 12.48, 'AtoB').toFixed(2) === '26.12', 'A->B must be delta - offset');
  assert(Model.oneWay(38.6, 0, 'BtoA') === 38.6 && Model.oneWay(38.6, 0, 'AtoB') === 38.6,
    'a zero offset must change nothing');
  // A partner clock 100 ms fast, as the probe's selftest drives it. The wrong sign
  // is out by twice the offset, which is exactly the failure clock.py:141-168 guards.
  const right = Model.oneWay(10, 100, 'BtoA'), wrong = Model.oneWay(10, 100, 'AtoB');
  assert(Math.abs((right - wrong) - 200) < 1e-9, 'the two signs must differ by twice the offset');
});

check('Arm is impossible on a fresh state and its refusal names every missing precondition', () => {
  const s = Model.initial('host');
  const why = Model.legal(s, 'arm');
  assert(typeof why === 'string' && why.startsWith('Blocked:'), 'a fresh state armed itself');
  for (const must of ['pattern publishing', 'OBS collection active', 'virtual camera on',
                      'camera is OBS Virtual Camera', 'both halves decode', 'partner connected',
                      'clock offset measured']) {
    assert(why.includes(must), 'the refusal does not name: ' + must);
  }
});

check('an unmeasured offset blocks Arm even when everything else is green', () => {
  const s = happyUntil('offset');
  assert(Model.legal(s, 'arm').includes('clock offset measured'), 'an unmeasured offset did not block Arm');
});

for (const role of ['host', 'guest']) {
  for (const sc of Model.SCENARIOS) {
    check('scenario "' + sc.title + '" runs to the end as ' + role, () => {
      let s = Model.initial(role);
      sc.steps.forEach((step, i) => {
        const [action, , , , expect, only] = step;
        if (only && only !== role) {
          // Host-only steps are shown greyed to the guest and skipped here; the
          // refusal itself is asserted by the "guest can never report a number" check.
          return;
        }
        const why = Model.legal(s, action);
        if (expect === 'refuse') {
          assert(why !== null, 'step ' + (i + 1) + ' (' + action + ') was supposed to be refused and was not');
        } else {
          assert(why === null, 'step ' + (i + 1) + ' (' + action + ') is illegal: ' + why);
        }
        const before = JSON.stringify(s.run) + JSON.stringify(s.self) + JSON.stringify(s.pair) + JSON.stringify(s.offset);
        const next = Model.reduce(s, action);
        assert(next === s, 'reduce must return the same state object');
        const after = JSON.stringify(s.run) + JSON.stringify(s.self) + JSON.stringify(s.pair) + JSON.stringify(s.offset);
        if (expect !== 'refuse' && !NOOP_STEPS.has(action)) {
          assert(before !== after, 'step ' + (i + 1) + ' (' + action + ') changed nothing');
        }
      });
      s = Model.reduce(s, 'report');
      if (sc.id === 'happy') {
        if (role === 'host') {
          assert(s.result, 'the host ended with no result');
          assert(s.run.exported, 'the host never exported');
        } else {
          assert(s.run.state === 'sent', 'the guest did not finish in "sent", it is ' + s.run.state);
          assert(s.result === null, 'the guest must never compute a result');
          assert(Model.legal(s, 'report') !== null, 'the guest was allowed to report a number');
        }
      }
      if (sc.id === 'offset' && role === 'host') {
        assert(s.result && s.result.verdict === 'unusable',
          'a relayed offset of ±59 ms against a ~51 ms figure must not be presentable, got ' +
          (s.result && s.result.verdict));
      }
      if (sc.id === 'camera') {
        assert(s.self.device === 'obs', 'the camera scenario did not recover to the OBS device');
        assert(!!s.self.geometry, 'the camera scenario did not get both halves decoding again');
        assert(Model.legal(s, 'arm') === null, 'the camera scenario did not become armable');
      }
      if (sc.id === 'spout') {
        assert(s.self.spout === 'denied', 'the spout scenario lost its denial state');
        assert(Model.legal(s, 'arm') !== null, 'a denied Spout sender must leave Arm blocked');
      }
      if (sc.id === 'short') {
        assert(s.run.state === 'refused', 'the short-capture scenario must end refused, it is ' + s.run.state);
        assert(s.result === null, 'a refused capture must not produce a number');
      }
      if (sc.id === 'lost' && role === 'host') {
        assert(s.result && s.pair.channel === 'manual paste', 'the paste fallback did not reach the result');
      }
    });
  }
}

check('the result verdict tracks the offset uncertainty, not the latency', () => {
  const direct = computeWith({ state: 'direct', ms: 12.48, unc: 0.4 });
  const relay = computeWith({ state: 'relay', ms: 12.9, unc: 59.0 });
  assert(direct.verdict === 'ok', 'a ±0.4 ms offset must be presentable, got ' + direct.verdict);
  assert(relay.verdict === 'unusable', 'a ±59 ms offset must not be presentable, got ' + relay.verdict);
});

// ---- helpers ---------------------------------------------------------------
function happyUntil(stopAction) {
  const steps = ['install', 'publish-spout', 'pair-start', 'pair-connected', 'prepare-obs',
    'obs-active', 'vcam-on', 'select-obs', 'probe-ok'];
  const s = Model.initial('host');
  for (const a of steps) {
    if (a === stopAction) break;
    const why = Model.legal(s, a);
    if (why) throw new Error('setup step ' + a + ' is illegal: ' + why);
    Model.reduce(s, a);
  }
  return s;
}

function computeWith(offset) {
  const s = happyUntil('offset');
  s.offset = Object.assign({ rtt: 0, jitter: 0, spread: 0, method: 'stub' }, offset);
  return Model.computeResult(s);
}

console.log('\n  ' + (failures ? failures + ' check(s) failed' : 'all checks passed'));
process.exit(failures ? 1 : 0);
