// What is on screen while the engine skips ahead, as it does where playback falls behind: it is told to ahead of each step in turn, which
// no player does at the same moment twice. So there is no browser here and no clock. The engine runs in Node, and gives the same each time.
// And how soon it tells what is on screen up to a cut, without which playback falls behind there.

import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { before, test } from 'node:test';
import { brotliDecompressSync, gunzipSync } from 'node:zlib';
import { audioFilters, complete, jobParts, SOUND_RATE, videoFilters, withPictures } from '../src/edit.js';
import { COPY, STEP } from '../src/ffmpeg.js';
import { openOutput } from '../src/files.js';
import { engineInNode, Film, withEdits, withTable } from './node.mjs';

// 6 s of 64 x 36 at 25 fps in open-GOP H.264 (-g 50 -bf 2): magenta up to 3 s, green up to 4 s, then blue. Its key pictures are at 0, 2 and 4 s.
const FILM = [
  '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',
];
// 8 s of the same size and silence, with a picture every 2 s, as where a screen was recorded (-g 2): magenta, blue, green, red. Its key pictures are
// at 0 and 4 s.
const SCREEN = [
  'H4sIAAAAAAACA+1XXWhcRRSeu5tNgxasktoogU5NRMFkc+/umibRaxPTaPCPolgQf5bZe2d3L3v/MjOb7Eax6w/S91YLPoSCT6KICOKDFir4VwWJzYvBPLQG6x/UBxESsVnP3N3N3vw01BfzksvOzJk53zlz5pzv',
  'cmcRQjgryr7FPQehCJIjtASZNDTHT2kIobYsoxSG3xyTCKUD7wKc3RqrVvMLY7+euTQ//tEbPd/j+a7Lf5QS/Snciw2PUayByJKaOoCTGtUGs4OgGI8DoO/RI2MP9qbwyNFRQJrUAMWo55dtmhU4oarJ3oSaSMJi',
  'Xgh/qK9vamoqPmmZ1LOJG/dYrk/uEs8LxwaM5wvLc/kQNkiGGLqGGc3qSWzSjO0ZBV0bUodUTFxilznV1VJySC1pWhI7VM/TEubFDEgHsc/LYAp9mpm6FlfBCDrsWCVqpqVHDSzSjLg5qmv92MgzzyFpMNWwYNS2',
  'LQ7SQGnANAQIxoSjqxACMac9l+oJrUfTcJZwkfZ5wfIlouZgwk972SynQu9NYJFnYCEd2Z5XIHmYpJtr3LYM2lxQscuCPQzLIULGYbmCMpsACNYzdpGRctrwHJ8ImBuQIsGI5YILADIiMVlGHCpdTVErlxe+nsAF',
  'Wgb1qpB2LBcm3KAuNYrSUWAsM8Ioz8OcGenVaAHJDN1gWexkICsyKJjoSUglnpCh6Gq8H0Rfeg1GUtL7B0Hggvp6Cls+pBjKCRVIQdEmoHqyFqgCHOyix1+NHVtZfGep/fy5idkriyfv52c65v78vGuOjD78WFHp',
  'uUwkNXfa/9+gPO0jbw78/NLS9f6h6OlDaH7EW3l77vRObratHvC6vKx4K5eK8LokbnvowsnDB7++Zy+b8W/+Vsxe/OvxyhdT2k6qtq08d9Zel9ZPbjg7rfwTXY4de31x8MTZ5fjYh+ePLLx14NSJW56/65Uvl/FO',
  'vrajPjHH8bxJqJPtTOZNtOaJ/oLQ/mGkIPlrPspa1Pr5MNryicKNyoAvawHkZ0Qh2DO60dv+jW6uZV/ZdQfTbmoKDmMntbloWtT9BrbKD45pERCwY25+9ic/Cya9edNmDY28n4WRR+V9bZy4pk0lRnkNvvlZ+Z2Y',
  'dAKn4TC7zZqu04R7RegYu4vMxjVZeYCLjA3ye1xwM4SZkdfUq6RCHrwbjcM43kDsfgTw2LYy8gq5WSE6qlXoU4AaVUx0XfUi2peD8d0P2qr3YlmTYdmN/Hj4nIJa879/etNX719ZWpKW7XDnqac0Gml44yJIdyO6',
  'FoR2zdbWeWM9UtfJcnfCuhHCh1s36KZDkYKvyCnpC9od0HpkybgwvKYewRFbRoHOc7AvlCHy1BYUi2xCMUX579TegmItDYp9d3WKfVxBsQtoM4pxr+iGkU/A3AxR7IU6xfZwZ43Ta6HXcJ1eL66jlwv/gMiGYyto',
  'Tz1U+fRTbgbFjFYqldshjy0w7hveGyjvA0xsIQYrsRuPH/0JtYKkRNbSpYbZSBelVKsiSoVoEV1HC+nrubocg/ZsXW4P0aWl5ktSaJUeEquC+TegfhqmfwNFZmDtVp7zTemAebbdoGfwUnTyTM5HTU09wmA3vWgK',
  'mae7HSoa+ToQLh4UnBHft8MFbLOAIf8CAtvwH38OAAA=',
];
// 6 s of the same size and silence, whose pictures come unevenly, as where a screen was recorded: 25 a second for 1.6 s, all magenta, and then one a second:
// blue, green, magenta, blue. Its key pictures are at 0 and 3 s.
const UNEVEN = [
  'H4sIAAAAAAAC/71UXWwUVRS+u11b/lmg/EVqL1BpUNrO7JbarYwyaYASa0IwFI0m29mZu91JZ3amM7ftLiG0NibAgyGGRJsh8edB0EQihhB8wICISnwhxgd+NAGiYEmM9MEENKXjuTNDd4sdHp3Muf',
  'fc737nu/eec2cQQjhLi6ZqGzpCUcR6sIQ0IPO62cwjVHFZN4wBhJCmD+QUNO2pGENoyQkUQewtPZHprEfHm9FjnyjorqOW1Av+G7TXW7Piv2qwLnr8OjOuy5o6b1hHFGpDv4poNi1FBLpebPR9XVEl',
  'cLCuPHp2tBJs364Lnt+QUzTr4cSAqpByYheMjQ4pr2iEcaLbdTWfBad6QPdEy7dZp/hzqxSLZMuOMa/f0rDvR2fbNKOB/61NbaWMc4oVLSQV7OB1qAP6joeMeZ3Ax5qaKSRammcqxArXhfZ5YLVHFD',
  'THvYlqeqD/rHPN2on7c3dgXM0KE2PNxU0do1sjqCo31h57ac25B/fvM4G4KdlmsBlm1RlqBZmekw4W4WzqVYE9IIXqy/hzg8qvLMNWwKHt0k3xsGdYwgCXyw7PbEPQX4C5PWUHAzzqQD8fbFFgiwNb',
  'wvYZ2NLAlgW2nK3/P1l9cE+Zv5rtx6ayUTpfrAp6oV+h7HZu1InXs2d1+U2E22tJpqmVV3WW6l/3WVmLwDWtfEdXJBhHrconXDf/y5Y7X92+2nH63Q1X8NW1f95ldwM3YNmwCObBtZI814qTPOFT2R',
  'RMdDQCoenlHVu2NTRjsasdmAqRYaLdMIsayVKc4LhkQ4JLJAHMUWq2NTUNDg42so/E0KR8o2H1NLFVGnNU14BjmFQ18nYblqWMJAs8hg9B4FuwQjKaIfcKfBvXxmEpL2lFmwhcIdnGFfhkEutE6Ndz',
  '2O7PgMdz2LSLEAxt2lIEvpGDKGiwrhaIkvY0ISRtSfkeIiSasZyzDF1Ks1hMLaJpqi0kcGuhVZEpQHKfLnCwB0nZY+QhgN/A8zgr2TRt2r2qyRi+QJ+ZNrJZm1ChIYFpzoIIG2Y1w+iVcjBIlzBbU2',
  'VSAjict7w1ZFWXKNuHmqfE0iQgAZ7R+i2pmJYN3ZQojGVIEvwl1TxIANGSGCdrSTphUoNE7clRE47QS4owLaRSqcBNw+9HSGzEtkzyRO5nWl48S4pF7ByMLTk9tWGhhY0F2cpiHb5fwjYGAyEJ6cR9',
  'bDsC1wicPpPper1UEFpS4NiUmEIzVk1IMxQVqtAMleuDErJ6oGH2YyUHRiqHJo813dh5a9dS9OO1MSKPnNm5aKt2/NQgrkM3gTNbdGoO9Lj/qOzPPF90nh0XD69/KwnAFz6Q2hQvJkbjl3zGAtHZvj',
  'e+r/NoZF5AAeS1M/Ghw+uHGYchC0VHnYgP/fZD9xQpLjqFQ7Hayc6jKJYsYQc+iNW6EInaX/TlF4nO6OeAQaxPDMBPzgL4d2IUeUwWvVh0vrwEIJMsUQG9eB1QT3RKdYnoXLnLUCZb2kC16Iy5DPaE',
  'K6akAb83stB13XWvMDi6cop/pOpR/ISPLw/B60N0ngvhbwvBd4fo9ITwB0P4+0Pw90J0joXwT4fwvw/hXw7Bfw/RuTcz7lTNrOOE5N8Jyb8zLf9PlvjT8l/jThw66OO7Q/Bp+a91H9z62Men5X/20O',
  'Tb3wC+VnT2j8zCMHFR/np8Wfe+qs17I8eqzr3useYOTX7604f+V/tm5Prk+aHbr5482PXH8b8O3llw/nDtr0e/e7rrWnf9z93+EqtkcXwghmuHuyITI2ch9iPAa0Rn/aa4WNn+1MLhkxXjbRU35re+',
  'EL0S3+0y8X8BjVrWHJAKAAA=',
];
// 4 s of the same size, all magenta with silence as its sound. Only the first is a key picture, and each has a megabyte of filling
// (-x264-params nal-hrd=cbr), as in a film of 210 Mbit/s: 100 MB, which Brotli makes this of.
const HEAVY = [
  'z///fyCeg03ZHvZi5eLGZKaVqarmwbS/fiv4///9aPvc/0ZEFNVkEgmRkMQ1pCHOIk1o4P/XZn6gpCeXWTPKZEWpqPE08hYizCTrfjlWRPzIDps9BSQvgB9m9S2rQGIMOBAZkCab5CDq1z4Bu+q/PVZA7pRD0JSw',
  'MffmfXyp3QMCReACqM7mnAuwRxklT0XYKBmhVq6MkZFREcLFyxgsN47NKiK1udXXqN1AuosWnV23LMBgrfEDnUpYw1YgDQOhRpbfHwbYb4U9OkxPe0tA2AQIJgC3me8+a6UdoBof8gCfklxbyQdYpvnJPtmLUJK+',
  'ogC0k601rzV0SgCSDZPQQLGo0cXidi3dqwCkW/re/4hKgM8w+wgAUOLRTXvW7YhXN0yLVpHeX0m8VWNpST5XUXTYqqZJsnVnyVcX3TZc+wjOyzbR5PUuPIeqJsBXkkuA7NPj7e773oz1mH5RYFJ8k4J8fwYWcLaA',
  'RYxMr1rozEib7Iz/D2j3+IyRTCxU/R/EuLU/mzVbZP788K8EPDgHCUER+Dy6EdgeeVyhM/c1+DoCl7iZt+Hvjx8A4QGFBAAEIIBoldqU6WjmDK4NrGTVHXkIgHhCKQEAEMB2wACIJpQ4iZJItq6m3YZBzThTDPDv',
  'ne2ARwEkgD8WgHC+C//DiiZycjU/AMB2ILQciGgFItaCP28MxPfZD/mD5kN99GfoT2yDeTEKdqfvhWO5c+F8+zYXepvh8rAcPJ54B5/nBsHaok14odLwwxPFMFpvkCCZyygWflRWeQtyrJVTIP0KJbb7ocKeTTUO',
  '0WhgQkbXr7xBz28FoO+3PzI3HjagpecROjq4m2U8PoMJntk0xUs0a3hDhnX8v5cNnJ2JJS69tcKNBrZxL8IGjnfb9cvZ9oLYtB+BNPY7fBC7HLOTPe43xTGht7hQbAOnlBzBGeHdnJPBbC7I9DWeZF2HFzkO4mi3',
  'F/igjw93I3CdexHegP/YLsX93vMMXz7kxR3T1+2YiusIocpBTqluJ2HUMpNw6lh3QX01RNKImCuafEbQ17yIwdur7sbDOuLFcwn348VO4ve7MWL584Y7PlfDM11J4YVuPuOV7nuRRk9WfZxW6vigrSSfpP0HPkWn',
  'Y3wTbPBDVA15k1WMf8n1iP8ZN53/k/ycXMms4k/ikxzMKVsBv+VL37qsU4SgQeCAdvpF3fzZObAd05FddTAt3WaW4MeaG04e4CVvoe+v2s7c+KAVSFNmBeG53QZQa4SCPAOvsrJSDgOnnRZo7yE5PemLeMudJFfj',
  'nHlwGMYQdmn5KHjTqJ6OVT4HNyywOSvHS8hqiTCKKYgAJQIxRIQSkRgiQYlEDJGhRCaGKFCiEENUKFGJIRqUaMQQHUp0YogBJQYxxIQSkxhiQYlFDLFFia1hp/PwGK9N/kb1AogBcPKsZq6x2UEStSxlANuZzmvq',
  'GMRWprJMDWI8w4tVqujHE6bykhrEeIYbi1QhwhM8eEkNfdjMCItUIcJWpvKUCvqwmcksUkU/NjLEUyrow2Ym85wyevEAF+apQIhHOPGYMnqxkYnMUwEf93BiljIE2MgQ65QQwz2cmKWMOG7Qxzol8HGL8TymiKj3',
  'r3UIp44FSCTugM4AlJiTseO6BCQT1fURqJH7QlZtCelUubXQeX76YxnXp8sHdK/d7ToA+wCKvZvT2Stphh8guSjpwuS9w0rYlYGFTAGLqQD+xc1Nh3D0uzR/T99jocjxlWCawzoC9pYi/3v6r2d577Nv/c/6VNck',
  'b8q82yyMDKEU/j6BTdvsVCxmIXXTwNmubLfBcYKf5w2ePG302JQ0NHzOyPbZEhqkUx3DrQgxZFNIYDelhyNCMJhC77Sp+MgDScjwgG5KJ/PPzkGaoiqahJFtuDTDulGu7jMM5Ig7T0J969tmSGJhas7kHRinIsuQ',
  'PEYhIiFV7naiACmSsGZCtvXZoCCG06pp2dDKkWrjsCEX6lcknIEG7jepyNZoAFEfi6bpJbMdWYVZukZtJ7WgZSO8hBAHuyQnTsa4HcUhOUDCiAzHMRMMyKSAnobJnQQZCb9geKFHZGvDTEWnkt6gz1Yjw1q1NCfR',
  'YYwNmoo/vRF+6DylSO7NoB7FtcolnFBcVrVBvBlWRGIL8xGSs8l8o2htJUo/bByQLXVZShdxu5NDWihCE4k+YAz/opfztibnekjCVtslTbWRpfq0Ru4GVW8QSw8KK8YtxinqNw/pIRTMZd94UMgw2UBqZr2pFEoZ',
  '2SMhhXZKaSishmXr26KR+bQacjF76Xt9iil7bD318DAxsae9AZllW5CwkFZvKkEJ50zfJ8I5IIACn+6vh+1nmnf7UQwH+I+/bb7RWEu9W/vf2ZfWtv3+fya3ffh+sW3xlXDi3qIHesc6NGW333U/96tAgqi9Eo0B',
  'd7EQaDUkn3798n9W9fTj+Ifs/1TQP+iFPzaT9XL7xHN3PQGc4FD8bwb9g56E83nC59Y/wJ2fnAVwwkP1wVD/Qy/hRAdK/Q9XhRMfKPU/fBVOcuDT/7Agol8zC6DSfyn1PwxTXwAO6GXLQKn/QV44+YFS/4M9vGL4',
  'S/0Pf2cWwCtHoNT/UC+can+p/wFePfyl/gd4zfCP+h+g2oOl/och4XXDX+p/gNcP3/DxAPz//wf+SMm6Me6xA5AgCIIgCIIgCIIgGAb+NjA0NgdjcEAPimPoi1MYynQraEku7l8ZQgCX+h+AXOp/AHGp/wEspf6H',
  'HsoCrHjU/zDot5KB8ul/oGespf6HH74u9T8guNT/gJRS/4NtudT/gOZS/wNGPv0Pn2MBbmZb6n94cbjU/4BL95oD/P//h3/WnR0YT4fD4fsPhyAIgiAIgtYiimJ4QAWKwyPVx3AdAAACdLaLX4SQlvofYC31PyBa',
  '6n9AnVL/w23jfPoffs/kV+p/cDjdgMpa6n+YqqX+B5qW+h/oTqn/AdvRUv8DU0v9Dywd9T+YfUv9D5ajpf4Hnqy4DfD//x/4x+mVLnnycW5wIt6owzAMwzAMwzAMdwAAAcI2MDQ2ByI7oG4BYjq8eeI0HMp0K2hJ',
  'Lu4rRkIwl/ofIFzqf4Byqf8BJqX+hx7KAox71P8wxLeSgfLpf6DPyZb6HyhqXep/QHOp/wEjpf4Hm3Wp/wHHpf4HvHz6Hz7HAry5Sqn/Aa1Rqf/BOn0FDfD//x/+x+mxZkaWs+XdexAEQRAEQRAEwWAwWGlutoGh',
  'sTlQ8YA2O6AegyXUYHEdAAACdFYjuYQColL/g4Cp1P8gECr1P3jQU+p/kLX69D/cN35K/Q853YDEXOp/GMml/gcUl/of0KrU/2A7LvU/YLnU/4DDo/4Hc7vU/yAel/of8GmSYoD////AHylZN8Y9dgASBEEQBEEQ',
  'BEEQBMPA3waGxuZgDA7oQXEMfXEKQ5luBS3Jxf1eTgjgUv8DkEv9DyAu9T+ApdT/0ENZgBWP+h8G/VYyUD79D/SMtdT/8MPXpf4HBJf6H5BS6n+wLZf6H9Bc6n/AyKf/4XMswM1sS/0PLw6X+h9w6fhcIJ1mNPBP',
  'MJYjhxUAAbwrUeCh/oc=',
];
const S = 1e6;
const size = { width: 64, height: 36, fpsNum: 25, fpsDen: 1 };
// Blue, then green: all that leads up to the green from the key picture before it is magenta, and was cut out.
const edit = complete({ parts: [{ startUs: 5 * S, endUs: 5.4 * S }, { startUs: 3 * S, endUs: 3.88 * S }] }, 6 * S);
const FIRST = 10; // frames of the first part, and of the second
const SECOND = 22;

let ff, blob, screen, uneven;

before(async () => {
  ff = await engineInNode();
  [blob, screen, uneven] = [FILM, SCREEN, UNEVEN].map((film) => new Film(new Uint8Array(gunzipSync(Buffer.from(film.join(''), 'base64')))));
});

const open = (decodeOutside, film = blob, what = edit, sound = false, joined = false) =>
  ff.openJob([{ blob: film, decodeOutside, sound }], null, {
    ...size, parts: jobParts(null, what, size), joined, video: true, audio: sound, encodeOutside: true, videoBitRate: 0, audioBitRate: 0,
    videoFilters: videoFilters(what, size), audioFilters: audioFilters(what),
  });

/** Which step of the second part reads the first picture that is its own. */
function ownStep() {
  const job = open(true);
  let steps = 0;
  for (let [part, step] = [0]; step !== STEP.DONE; ) {
    step = job.step();
    if (step === STEP.PART) part++;
    else if (part === 1 && step === STEP.PACKET && job.packet().ptsUs >= 3 * S) break;
    else steps += part;
  }
  job.close();
  return steps;
}

/** The colour of each frame if the engine is told to skip ahead of step `at` of the second part, and `lasts`: ahead of each one after it as well. */
function played(at, lasts = false, what = edit, second = SECOND) {
  // Put another cut after this one: skip alone leaves the last part playing until the clock catches up.
  const job = open(false, blob, complete({ parts: [...what.parts, { startUs: 0, endUs: 0.4 * S }] }, 6 * S));
  const frames = Array(FIRST + second).fill('none');
  const take = () => {
    for (let frame; (frame = job.pull()); ) {
      const [blue, red] = frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16] > 128);
      frames[frame.number] = blue ? (red ? 'magenta' : 'blue') : red ? 'red' : 'green';
    }
  };
  let steps = 0, decoded = 0;
  for (let [part, step] = [0]; step !== STEP.DONE; ) {
    if (part === 1) {
      if (steps === at || (lasts && at >= 0 && steps > at)) job.hurry(null, { skip: true });
      steps++;
    }
    step = job.step();
    if (step === STEP.PART) part++;
    else if (part === 1 && step === STEP.MORE && ff.cell(0) === 1) decoded++;
    take();
  }
  take();
  job.close();
  return { steps, decoded, second: frames.slice(FIRST, FIRST + second), first: frames.slice(0, FIRST) };
}

function check(lasts) {
  const { first, second, steps, decoded } = played(-1);
  assert.deepEqual([first, second], [Array(FIRST).fill('blue'), Array(SECOND).fill('green')]);
  const own = ownStep();
  assert.ok(played(2, lasts).decoded < decoded, 'some pictures must actually go undecoded');
  assert.ok(own > 20 && steps - own > 20, `step ${own} of ${steps}`);
  const wrong = [];
  for (let at = 0; at < steps; at++) {
    const seen = new Set(played(at, lasts).second); // blue is what stays of the first part
    if ([...seen].some((colour) => colour !== 'green' && colour !== 'blue')) wrong.push(`ahead of step ${at}: ${[...seen]}`);
    else if (at > own && !seen.has('green')) wrong.push(`ahead of step ${at}: nothing of the part`);
  }
  assert.deepEqual(wrong, []);
}

test('skipping ahead of any step shows nothing that was cut out, and loses no part of which a picture was read', () => check(false));
test('nor does it where the engine goes on skipping from then on', () => check(true));

test('a part begins with the first picture of its own that comes, where what leads up to it was skipped', () => {
  // Magenta; then green, before which there is magenta that was cut out, and from the next key picture on blue.
  const keyed = complete({ parts: [{ startUs: 0, endUs: 0.4 * S }, { startUs: 3 * S, endUs: 4.6 * S }] }, 6 * S);
  const { second, steps } = played(-1, false, keyed, 40);
  assert.deepEqual(second, [...Array(25).fill('green'), ...Array(15).fill('blue')]);
  const late = [];
  for (const lasts of [false, true]) {
    for (let at = 0; at < steps; at++) {
      const own = played(at, lasts, keyed, 40).second.findIndex((colour) => colour !== 'magenta');
      if (own !== 0) late.push(`ahead of step ${at}${lasts ? ' and all after it' : ''}: from frame ${own} on`);
    }
  }
  assert.deepEqual(late, []);
});

test('a cut at a picture ends the part before it at once, however far away the next picture is', () => {
  for (const at of [2, 4]) { // the one of 2 s is decoded from the one before, that of 4 s is a key picture
    const job = open(false, screen, complete({ parts: [{ startUs: 0, endUs: 0.4 * S }, { startUs: at * S, endUs: (at + 1.6) * S }] }, 8 * S), true);
    let [samples, frames] = [0, 0];
    for (let step; step !== STEP.DONE && frames < FIRST; ) {
      step = job.step();
      for (let sound; (sound = job.pullSound()); ) samples += sound[0].length;
      while (job.pull()) frames++;
    }
    job.close();
    assert.ok(samples < 0.6 * SOUND_RATE, `at ${at} s: only after ${samples / SOUND_RATE} s of sound`); // 0.4 s of it are the first part's
  }
});

/**
 * Plays parts of a film, each `[from, until, file]` in seconds, where every picture that FFmpeg decodes takes `costUs`: when each frame came and
 * what colour it has, how many pictures were decoded for each part, how much sound one step gave at most, and when all was done.
 */
function slowly(parts, costUs, film = blob) {
  const what = complete({ parts: parts.map(([from, until, file = 0]) => ({ file, startUs: from * S, endUs: until * S })) }, { 0: 6 * S, 1: 6 * S });
  const job = ff.openJob([film, film].map((file) => ({ blob: file, decodeOutside: false, sound: false })), null, {
    ...size, parts: jobParts(null, what, size, { input: (part) => part.file }), joined: true, video: true, audio: true, encodeOutside: true, videoBitRate: 0, audioBitRate: 0,
    videoFilters: videoFilters(what, size), audioFilters: audioFilters(what),
  });
  const [frames, decoded] = [[], parts.map(() => 0)];
  let [now, part, samples, most] = [0, 0, 0, 0];
  for (let step; step !== STEP.DONE; ) {
    job.hurry(null, { lostUs: now + 2 * costUs, nearUs: now + 2 * costUs + 500_000, costUs });
    step = job.step();
    if (step === STEP.PART) part++;
    if (step === STEP.MORE && ff.cell(0) === 1) {
      now += costUs;
      decoded[part]++;
    }
    let came = 0;
    for (let sound; (sound = job.pullSound()); ) came += sound[0].length;
    samples += came;
    most = Math.max(most, came / SOUND_RATE);
    for (let frame; (frame = job.pull()); ) {
      const [blue, red] = frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16] > 128);
      frames.push({ dueUs: (frame.number * S) / 25, cameUs: now, colour: blue ? (red ? 'magenta' : 'blue') : 'green' });
    }
  }
  job.close();
  assert.equal(samples, Math.round(parts.reduce((sum, [from, until]) => sum + until - from, 0) * SOUND_RATE));
  return { frames, decoded, most, doneUs: now };
}

test('behind on pictures, FFmpeg decodes none that is over where the edit ends', () => {
  // Neither has another key picture. 16 pictures of the one can be there by then, and none of the last part of the other: 30 lead up to it.
  for (const [parts, endS, least] of [[[[0, 1.6]], 1.6, 10], [[[0, 0.4], [3.2, 3.6]], 0.8, 4]]) {
    const { decoded, doneUs } = slowly(parts, 100_000);
    const all = decoded.reduce((sum, n) => sum + n);
    assert.ok(all >= least && doneUs <= endS * S, `${decoded} decoded, done at ${doneUs / S} s of ${endS}`);
  }
});

test('the MP4 index gives the times of pictures in display order, including B frames', () => {
  const reader = ff.openReader(blob, { video: false, audio: false });
  try {
    const times = reader.pictureTimes(0);
    assert.deepEqual(times, Float64Array.from({ length: 150 }, (_, i) => i * 40_000));
    for (const cut of [2_985_000, 4_015_000]) {
      const i = times.findIndex((us) => us >= cut);
      assert.deepEqual(reader.nextTo(0, cut), { before: times[i - 1], after: times[i] });
    }
  } finally {
    reader.close();
  }
});

test('an MP4 that breaks off keeps the index of just the whole pictures', () => {
  // The last four packets in this file start at 5.92, 5.84, 5.88 and 5.96 s, in that order.
  // At 5426 bytes the first is whole but the two B pictures before it on screen are missing.
  for (const [bytes, count, lastUs] of [[5425, 146, 5_800_000], [5426, 147, 5_920_000], [blob.size - 1, 149, 5_920_000]]) {
    const reader = ff.openReader(blob.slice(0, bytes), { video: false, audio: false });
    try {
      const times = reader.pictureTimes(0);
      assert.equal(times.length, count);
      assert.equal(times.at(-1), lastUs);
      assert.deepEqual(reader.nextTo(0, 2_985_000), { before: 2_960_000, after: 3_000_000 });
    } finally {
      reader.close();
    }
  }
});

/** The pictures of an MP4 as an AVI, `how` as options of `ffmpeg`: that says when each is decoded, and nothing of when it is shown. Where no rate is given it has 23 empty chunks between two. */
async function asAvi(bytes, ...how) {
  const dir = await mkdtemp(join(tmpdir(), 'skip-'));
  try {
    await writeFile(join(dir, 'film.mp4'), bytes);
    execFileSync('ffmpeg', ['-v', 'error', '-i', join(dir, 'film.mp4'), '-c', 'copy', ...how, join(dir, 'film.avi')]);
    return new Film(new Uint8Array(await readFile(join(dir, 'film.avi'))));
  } finally {
    await rm(dir, { recursive: true });
  }
}

/** What a decoder outside gets of a film up to `endUs`, from the key picture before `startUs` on. */
function packets(film, endUs, startUs = 0) {
  const job = open(true, film, complete({ parts: [{ startUs, endUs }] }, endUs));
  const all = [];
  for (let step; step !== STEP.DONE; ) if ((step = job.step()) === STEP.PACKET) all.push(job.packet());
  job.close();
  return all;
}

test('of an AVI with B pictures it is told when each picture is shown', async () => {
  // FFmpeg shows each as soon as the next packet has come, a picture later than the MP4 says, and the last one is over by then.
  const LATER = 40_000, lengthUs = 6 * S + LATER;
  const mp4 = packets(blob, 6 * S).map(({ ptsUs }) => ptsUs + LATER);
  assert.ok(mp4.length === 150 && mp4.some((us, i) => us < mp4[i - 1]));
  for (const avi of [await asAvi(blob.bytes, '-r', '25'), await asAvi(blob.bytes), await asAvi(blob.bytes, '-r', '25', '-bsf:v', 'h264_mp4toannexb', '-tag:v', 'H264')]) {
    const all = packets(avi, lengthUs);
    assert.deepEqual(all.map(({ ptsUs }) => ptsUs), mp4);

    // A cut may begin with any picture that a decoder can start with, but none of its own is missing.
    const numberOf = ({ data }) => all.findIndex((packet) => Buffer.compare(packet.data, data) === 0);
    for (let from = 0; from < 150; from += 7) {
      const [startUs, endUs] = [from, Math.min(from + 1 + (from % 5), 150)].map((n) => n * 40_000 + LATER);
      const some = packets(avi, endUs, startUs);
      assert.deepEqual(some.map(({ ptsUs }) => ptsUs), some.map((packet) => mp4[numberOf(packet)]));
      assert.deepEqual(mp4.filter((us) => us >= startUs && us < endUs && !some.some(({ ptsUs }) => ptsUs === us)), [], `from ${startUs} to ${endUs}`);
    }

    const reader = ff.openReader(avi, { video: false, audio: false });
    try {
      assert.equal(reader.info().durationUs, lengthUs);
      assert.equal(reader.firstAt(0), LATER);
      for (let us = LATER; us < lengthUs; us += 11 * 40_000) {
        const next = us + 40_000 < lengthUs ? us + 40_000 : Infinity;
        for (const at of [us, us + 39_999]) assert.deepEqual(reader.stayAt(0, at), { fromUs: us, untilUs: next }, `at ${at}`);
      }
    } finally {
      reader.close();
    }

    // So it can be copied: the first picture is there from the start, as the player has it, and all others in their places.
    const made = lengthAndTimes(await copied(avi.bytes, lengthUs));
    assert.deepEqual(made, { lengthUs, timesUs: mp4.map((us) => (us === LATER ? 0 : us)).sort((a, b) => a - b) });
  }
});

const film = (bytes) => new Film(new Uint8Array(bytes));
const cells = (...all) => all.reduce((to, n, i) => (to.writeUInt32BE(n, 4 * i), to), Buffer.alloc(4 * all.length));

// The headers of an encoder that has another quantiser for the colours: +2 and not -2 in the PPS. A picture decoded by the wrong ones has other colours.
function otherwise(entry) {
  const to = Buffer.from(entry);
  const at = to.indexOf(Buffer.from('2c8bfdf8f8', 'hex'));
  assert.ok(at > 0);
  to.set([0x24, 0x89], at);
  return to;
}

/** What joining clips of two encoders as they are leaves: a chunk with the packets before `first`, here the key picture at 4 s, and one with the others, which go by a second sample description. */
function twoClips(bytes, first = 99, change = otherwise) {
  let [all, size] = [0, 0];
  withTable(bytes, 'stsz', (table) => {
    all = table.readUInt32BE(8);
    for (let i = 0; i < first; i++) size += table.readUInt32BE(12 + 4 * i);
    return table;
  });
  const described = withTable(bytes, 'stsd', (table) => Buffer.concat([cells(0, 2), table.subarray(8), change(table.subarray(8))]));
  const chunks = withTable(described, 'stsc', () => cells(0, 2, 1, first, 1, 2, all - first, 2));
  return withTable(chunks, 'stco', (table) => cells(0, 2, table.readUInt32BE(8), table.readUInt32BE(8) + size));
}

test('each clip of two encoders is decoded by its own headers, wherever an edit list or a cut begins and ends', () => {
  // The colours in the middle of every frame, decoded by FFmpeg.
  const seen = (bytes, lengthS, parts = [[0, lengthS]]) => {
    const job = open(false, film(bytes), complete({ parts: parts.map(([from, until]) => ({ startUs: Math.round(from * S), endUs: Math.round(until * S) })) }, lengthS * S));
    const colours = [];
    for (let step; step !== STEP.DONE; ) {
      step = job.step();
      for (let frame; (frame = job.pull()); ) colours[frame.number] = frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16]).join();
    }
    job.close();
    return colours;
  };
  const whole = withEdits(blob.bytes, [[6000, 0]]);
  const [ones, others] = [whole, withTable(whole, 'stsd', (table) => Buffer.concat([table.subarray(0, 8), otherwise(table.subarray(8))]))].map((bytes) => seen(bytes, 6));
  assert.equal(ones.length, 150);
  assert.notEqual(ones[120], others[120]);
  // The two pictures ahead of 4 s are decoded after the key picture there, so their references are of both.
  const wanted = ([from, until]) => Array.from({ length: Math.round((until - from) * 25) }, (_, i) => Math.round(from * 25) + i).map((n) => (n < 98 ? ones[n] : n < 100 ? null : others[n]));
  const wrong = [];
  const compare = (name, got, parts) => {
    const want = parts.flatMap(wanted);
    const bad = want.filter((colour, i) => colour !== null && got[i] !== colour).length;
    if (bad > 0 || got.length !== want.length) wrong.push(`${name}: ${bad} of ${want.length}`);
  };
  // Trimmed by an edit list, and put together of several pieces: in seconds of the film.
  for (const parts of [[[0, 6]], [[3, 5.2]], [[4.4, 5.6]], [[0.4, 1.2], [4.4, 5.2]], [[4.8, 5.6], [0.4, 1.2]], [[4.8, 5.6], [4.4, 5.2], [2.4, 3.2], [4.4, 4.8]]]) {
    const lengthS = parts.reduce((sum, [from, until]) => sum + until - from, 0);
    compare(`edits ${JSON.stringify(parts)}`, seen(twoClips(withEdits(blob.bytes, parts.map(([from, until]) => [Math.round((until - from) * 1000), Math.round(from * 1000)]))), lengthS), parts);
  }
  // Cut here. The packet with which the second clip begins can be the one that ends the first part.
  for (let end = 3.6; end < 3.93; end += 0.04) for (const parts of [[[3.2, end], [4.4, 5]], [[3.2, end], [2.4, 2.8], [4.8, 5.2]]]) compare(`parts ${JSON.stringify(parts)}`, seen(twoClips(whole), 6, parts), parts);
  assert.deepEqual(wrong, []);
});

test('each clip of two encoders is heard at its own rate, wherever the part before it ends', async () => {
  const dir = await mkdtemp(join(tmpdir(), 'skip-'));
  let tone;
  try {
    execFileSync('ffmpeg', ['-v', 'error', '-f', 'lavfi', '-i', 'sine=1000:r=48000:d=5', '-c:a', 'aac', join(dir, 'tone.mp4')]);
    tone = await readFile(join(dir, 'tone.mp4'));
  } finally {
    await rm(dir, { recursive: true });
  }
  // The second clip begins with packet 95, at 2.005 s behind the priming, and calls the 48 kHz 44.1 kHz. So its 1000 Hz are 919 Hz, and last longer.
  const clips = twoClips(withTable(tone, 'stts', () => cells(0, 2, 95, 1024, 141, 1115)), 95, (entry) => {
    const to = Buffer.from(entry);
    const at = to.indexOf(Buffer.from('1188', 'hex'));
    assert.ok(at > 0);
    to.set([0x12, 0x08], at);
    return to;
  });
  const wrong = [];
  for (let end = 1.94; end < 2.06; end += 0.005) {
    const job = ff.openJob(film(clips), null, {
      parts: [[1, end], [3, 3.5]].map(([from, until]) => ({ startUs: Math.round(from * S), endUs: Math.round(until * S), speed: 1 })), video: false, audio: true, decodeOutside: false, encodeOutside: true,
      width: 0, height: 0, fpsNum: 0, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
    });
    const sound = [];
    for (let piece; (piece = job.pullSound()) !== false; ) {
      if (piece === null) job.step();
      else sound.push(...piece[0]);
    }
    job.close();
    const second = sound.slice(-0.4 * SOUND_RATE);
    const hz = second.filter((v, i) => i > 0 && v < 0 !== second[i - 1] < 0).length / 2 / 0.4;
    if (Math.abs(hz - 919) > 10) wrong.push(`${end.toFixed(3)}: ${hz} Hz`);
  }
  assert.deepEqual(wrong, []);
});

/** The file that copying the pictures of an MP4 up to `endUs` makes, from the one at `startUs` on. */
async function copied(bytes, endUs, startUs = 0, copy = COPY.PICTURES) {
  const output = await openOutput(null, null, 'memory');
  const job = ff.openJob(film(bytes), output, {
    parts: [{ startUs, endUs, speed: 1 }], copy, video: true, audio: false, decodeOutside: false, encodeOutside: false,
    width: 0, height: 0, fpsNum: 0, fpsDen: 0, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
  });
  let file;
  try {
    while (job.step() !== STEP.DONE) { /* on */ }
    job.finish();
  } finally {
    job.close();
    file = await output.close();
  }
  return Buffer.from(await file.arrayBuffer());
}

test('pictures of the clip whose headers the file begins with can still be copied, others not', async () => {
  const clips = twoClips(withEdits(blob.bytes, [[6000, 0]]));
  await copied(clips, 3.6 * S);
  await assert.rejects(copied(clips, 6 * S), /Not yet implemented/);
});

test('a copy of a trimmed film tells which of its own pictures no other needs', async () => {
  // ffmpeg -f lavfi -i color=s=64x64:r=1:d=4 -c:v libx265 -pix_fmt yuv420p -x265-params keyint=2:min-keyint=2:scenecut=0:bframes=0:info=0 -tag:v hvc1 four.mp4
  const four = gunzipSync(Buffer.from([
    'H4sIAAAAAAACA41SPWgUQRT+5lbxPA7v0ENOWMIpJ/4XCYmFICxqESTYaSXi3s4sO2Qnu+xMFmNxJr1FSJH6FEshRbQ3oKmtrK2MpaJCEMOamdvzNhcjPmb27bz3vZn38wGwfbUQcxkJoAStuYwmRDw5DqDsJ4wB',
    'uCOoqwDUz5O1E4ufuJ1lD7593Vl/A6BSIu+Pduub575fA3D8InlZ/vGut9XdeJK9eL20hY855lS3vnlWYywqoigFEIo0oNgj1meg1gOBXkMhe1GjZwf/lBJQWleJOwvgvpo1b1r7b6v19kX+z7vOnwTajCoJwGah',
    'VMOI/F4TW7okKHcBtAQdrd0xmLtvzeFKQMNk4Ek5ZUXkPU5ZNO3O0ZBpDPkg+JwPoJEKc2kxzTbt+2yaML9QRnU+CVv9f7IqVScESEUqSQuYn0HqjR/QCp2vg2nAbIOozrip1wp559HE1am/DaKZZbqaIPVuEvJw',
    'l0/Lxjz2Bb92treBmqVH33RIlWSZBlgaYek1trK4/AwEF24QMuLptZYOr95emVkjQVkb+h/nOQiO3CIbyaszejwVn7PQFFGPXRnnFend6KhkMK6ng0ylMqMcVH4on3FTKimHtDI+TSVbKukV8HmM0W2p5ONCF7S9',
    'AeAYgJO5bkjlRYX4ywCuz1OlqTIlmNFaThdpIShP3DgOiy0u813u/QYLa5+61gMAAA==',
  ].join(''), 'base64'));
  // Of the four only the last is one, and the edit list shows the last two.
  const trimmed = withTable(withEdits(four, [[2000, 2000]]), 'sdtp', () => cells(0, 0x00000008));
  const made = await copied(trimmed, 2 * S);
  const at = made.lastIndexOf('sdtp');
  assert.ok(at > 0, 'it does not tell');
  assert.deepEqual([...made.subarray(at + 8, at + 10)].map((mark) => (mark >> 2) & 3), [0, 2]);
});

test('a copy of a film with a transparent layer has the headers of that layer', async () => {
  // Apple's encoder made it (AVAssetWriter, `hevcWithAlpha`): 64 x 64, four pictures of a second each, whose right half is transparent. The first and the third are key pictures.
  const clear = gunzipSync(Buffer.from([
    'H4sIAAAAAAACA2NgYBBJK6ksKCxRUGAAAijNUZ6ZksrAwPg0NyWxBMi39mNkNXIP87oT4+NsP+X9UUGbi84rGBkYmBkYmcEkEwODnwI3iAlEPE9n8TBPdGfk/Q8EDUDtBhqM6yV6Wd6//yD/X1nDfTHD/ovPrvD/',
    'm3zx7/zsv458ac47qrRfH13/YobrRau9H7RcJcBWcuKwkhluZTsDwsolqFbKanBOfjH/N/euzhu9vxUTpz16V8Vv2rDc5fLa/7VGIAXKTIwXGNdkOHpsbPga+PmD6D/F4P+tN+ovbDhyh7FhoQzb5QX8IGcIMXEu',
    'YciWEprT8Mtzi5PGYnNzFqCoNDA8RNEdB3EWyGx9oH+V9B+8NOT+/2fLW/aZ3/9sfnv/z3n/P792ugm9CHtpNaXwwvxVDVMXnuzWEWs+sB9sIic+Ewl6RxHiHZdujs/tJjz//1x8/F9F5d6q0PbGlXPCLFbUn7qA',
    'yzMsTrn5+WVA2ZzcsowUUCJ4HtXjCMIMDEwRDAycCQzAYGdkQAIoHEy+AwNeAIw45nMlRYnZQHZMSTbYTn6EnTDTgPYy4LcHq70OcAe4lCQWgBKvSHJOahoDqpxIQVE+hlhqHoaYSmpKSTGQlknNKS5B2Ap1G9h+',
    'ZqbclMxEIEMhNwV7+IUeAas2zEjJKQIxcjNyisqAGSyxoCAH5nYB5/yiVAXfVKBRCmFAuXyg5pW5mXkgB4mU5YINZmRwaGAAQSCwgBmWAjQsMSezGNkwcSTDXBJLEhU8EvNSclJB6lVSIGbKpBRBAwXiDR6QGRA2',
    'k2FxSRLQLEab4pLiFIQaRp2MsmRDzKBngmAHIPQAMj1gKlg8XMOc8SUEhf//geQxoKnOjIygEN0AFpb7wPDn748fDAzcLAuA9mg6MPII/v8PUsAMUgHOFHLibP/lOBg4DDSCGwIYFAJ4JP7ETVgIdIaKEyMjmtIF',
    'IgqOB/s7xHeKuer/2fnH/0UDg6YTJ7oqD1YOgYLkR6zvXCd6/9erF/41u5GRUcFhEdBMdhfGA0VfglMYOF04Pdi42bpyGtSBDuP0Y1zKIsBQP6EBEn65wDgDlUpgIFmcXpACCqTiyrxkaHgxigAJk+Kk9AIGhAQL',
    'TBIpUNH5EsUl4FQIk2OBpCyQeHExUiyA5JhBiak4pQRsh4KAggAosoHqkrGYDcIqQLkqpEgBuecyENsC8SRQOQwyprgkOR9JXgWIvwO1mwDxMQAjmyARQwYAAA==',
  ].join(''), 'base64'));
  const header = (film) => film.subarray(film.indexOf('hvcC') + 4, film.indexOf('hvcC') - 4 + film.readUInt32BE(film.indexOf('hvcC') - 4)).toString('hex');
  assert.match(header(clear), /420901.*440948/); // an SPS and a PPS of layer 1, without which Apple's players show nothing at all

  // What else the header says of the film stays too, even where the VPS says otherwise: here a level below that one.
  const lower = Buffer.from(clear);
  lower[lower.indexOf('hvcC') + 4 + 12]--;
  for (const film of [clear, lower]) for (const startUs of [0, 2 * S]) assert.equal(header(await copied(film, 4 * S, startUs)), header(film), `from ${startUs}`);

  // From MPEG-TS (Annex B) a smart copy makes the same header via FFmpeg, keeping the layer-1 SPS and PPS too.
  const dir = await mkdtemp(join(tmpdir(), 'skip-ts-'));
  let ts;
  try {
    await writeFile(join(dir, 'clear.mov'), clear);
    execFileSync('ffmpeg', ['-v', 'error', '-i', join(dir, 'clear.mov'), '-c', 'copy', join(dir, 'clear.ts')]);
    ts = await readFile(join(dir, 'clear.ts'));
  } finally {
    await rm(dir, { recursive: true });
  }
  const plainTs = header(await copied(ts, 4 * S, 0));
  assert.match(plainTs, /420901.*440948/);
  for (const startUs of [0, 2 * S]) {
    assert.equal(header(await copied(ts, 4 * S, startUs, COPY.PICTURES | COPY.SMART_VIDEO)), plainTs, `ts smart from ${startUs}`);
  }

  // A bridge keyframe's own hvcC also comes from FFmpeg, so non-4:2:0 / 10-bit SPS fields are never overwritten with 4:2:0 8-bit.
  // ffmpeg -f lavfi -i color=c=blue:s=64x64:r=1 -frames:v 1 -c:v libx265 -pix_fmt yuv422p10le -x265-params info=0:log-level=error -f hevc -
  const bridge = gunzipSync(Buffer.from('H4sIAAAAAAACA2NgYGB0YORh/P+fhYOBgZlhLphkkJs6g5MBKOXEyIgqvkGhkeVmatokn/WMGWAhCOEAUuzCeLBoixKQyajBuF644en9Hf//Hfm9oXr5i797/gdtm9wAAPYrjP1tAAAA', 'base64'));
  const output = await openOutput(null, null, 'memory');
  const job = ff.openJob(film(clear), output, {
    parts: [{ startUs: 0, endUs: 3 * S, speed: 1 }], copy: COPY.PICTURES | COPY.SMART_VIDEO, video: true, audio: false, decodeOutside: false, encodeOutside: false,
    width: 0, height: 0, fpsNum: 0, fpsDen: 0, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
  });
  let withBridge;
  try {
    job.setCopyWindow(0, 2 * S);
    while (job.step() !== STEP.DONE) { /* copy first two seconds */ }
    job.writeBridgePacket(bridge, 2 * S, S, true);
    job.finish();
  } finally {
    job.close();
    withBridge = Buffer.from(await (await output.close()).arrayBuffer());
  }
  const boxes = [];
  for (let i = 0; (i = withBridge.indexOf('hvcC', i)) >= 4; i += 4) {
    const size = withBridge.readUInt32BE(i - 4);
    boxes.push(withBridge.subarray(i + 4, i - 4 + size));
  }
  assert.equal(boxes.length, 2);
  assert.deepEqual([boxes[1][16] & 3, (boxes[1][17] & 7) + 8, (boxes[1][18] & 7) + 8], [2, 10, 10]);
});

// Edits of the pictures and of the sound of `SCREEN`, whose pictures last 2 s each: `[lengthMs, startMs]`, with null for a gap.
const LISTS = {
  'one piece': [[[8000, 0]], [[8000, 0]]],
  'the pictures begin late': [[[2000, null], [4000, 4000]], [[4000, 0]]],
  'the sound begins late': [[[4000, 4000]], [[2000, null], [4000, 0]]],
  'both begin late': [[[2000, null], [4000, 4000]], [[1000, null], [2000, 0]]],
  'both begin late, the sound ends last': [[[2000, null], [4000, 4000]], [[1000, null], [6000, 0]]],
  'a pause': [[[4000, 0], [1000, null], [4000, 4000]], [[4000, 0]]],
  'late, and a pause': [[[2000, null], [4000, 0], [1000, null], [4000, 4000]], [[4000, 0]]],
  'all of it twice': [[[8000, 0], [8000, 0]], [[4000, 0]]],
  'the end before the beginning': [[[4000, 4000], [4000, 0]], [[4000, 0]]],
  'the end before all, and more of it than there is': [[[4000, 4000], [11000, 0]], [[4000, 0]]],
  'more than there is': [[[6000, 4000]], [[4000, 0]]],
  'far more than there is': [[[11000, 4000]], [[4000, 0]]],
  'late, and more than there is': [[[2000, null], [6000, 4000]], [[4000, 0]]],
  'more of the sound than there is': [[[4000, 4000]], [[6000, 4000]]],
  'a gap behind one piece': [[[6000, 0], [3000, null]], [[4000, 0]]],
  'a gap behind two pieces': [[[4000, 4000], [2000, 0], [3000, null]], [[4000, 0]]],
  'late, and a gap at the end': [[[2000, null], [4000, 4000], [2000, 0], [3000, null]], [[1000, null], [4000, 0]]],
};

/** An MP4 with these edits, and what they say, counted from where the film begins: how long it is, how long its pictures go on, when each comes and which of the four it is. */
function edited([pictures, sound]) {
  const begins = Math.min(...[pictures, sound].map(([[ms, start]]) => (start === null ? ms : 0)));
  const [endsUs, soundEndsUs] = [pictures, sound].map((edits) => {
    const last = edits.findLastIndex(([, start]) => start !== null); // nothing is shown in a gap behind it
    const [ms, start] = edits[last];
    return (edits.slice(0, last).reduce((sum, [before]) => sum + before, Math.min(ms, 8000 - start)) - begins) * 1000;
  });
  const [timesUs, numbers] = [[], []];
  let at = -begins;
  for (const [ms, start] of pictures) {
    for (let t = 0; start !== null && t < Math.min(ms, 8000 - start); t += 2000) {
      timesUs.push((at + t) * 1000);
      numbers.push((start + t) / 2000);
    }
    at += ms;
  }
  const bytes = withEdits(withEdits(screen.bytes, sound, 1), pictures);
  return { bytes, lengthUs: Math.max(endsUs, soundEndsUs), picturesUs: endsUs, timesUs, numbers };
}

/** The same MP4, for one of whose pictures the file ends too soon. */
const without = (bytes, number) =>
  withTable(bytes, 'stco', (places) => {
    const others = Buffer.from(places);
    others.writeUInt32BE(bytes.length, 8 + 4 * number);
    return others;
  });

function lengthAndTimes(bytes) {
  const reader = ff.openReader(film(bytes));
  try {
    const { durationUs, video } = reader.info();
    return { lengthUs: durationUs, timesUs: [...reader.pictureTimes(video)] };
  } finally {
    reader.close();
  }
}

test('an MP4 lasts from where its edit lists begin to the end of their last pieces, whatever pauses or comes again', () => {
  for (const [name, edits] of Object.entries(LISTS)) {
    const { bytes, lengthUs, timesUs } = edited(edits);
    assert.deepEqual(lengthAndTimes(bytes), { lengthUs, timesUs }, name);
  }
});

test('one piece lasts as long as the MP4 says, unless it asks for more than the pictures can fill', () => {
  const short = withEdits(screen.bytes, [[4000, 0]], 1); // so that the pictures end last
  // Lengths are rounded to the clock of the film, which counts milliseconds here.
  assert.deepEqual(lengthAndTimes(withEdits(short, [[4001, 4000]])), { lengthUs: 4001 * 1000, timesUs: [0, 2 * S] });
  // Of the four the third in the file is shown last, from 3 s on. That it lasts until 8 s only the sum of all tells, since its own time ends as the fourth is decoded.
  const swapped = withTable(withTable(withEdits(short, [[8000, 1000]]), 'stts', () => cells(0, 2, 3, 1000, 1, 5000)), 'ctts', () => cells(0, 3, 2, 1000, 1, 2000, 1, 0));
  assert.deepEqual(lengthAndTimes(swapped), { lengthUs: 8 * S, timesUs: [0, S, 2 * S, 3 * S] });
});

test('the pictures of an MP4 are copied to where its edit list ends, unless one is missing there', async () => {
  for (const [name, edits] of Object.entries(LISTS)) {
    if (name.includes('a pause')) continue; // before which there is a picture that is not shown, and that ends a copy
    const { bytes, lengthUs, picturesUs, timesUs: [first, ...others], numbers } = edited(edits);
    const copy = await copied(bytes, lengthUs, first).catch((error) => assert.fail(`${name}: ${error.message}`));
    assert.deepEqual(lengthAndTimes(copy), { lengthUs: picturesUs - first, timesUs: [0, ...others.map((us) => us - first)] }, name);
    await assert.rejects(copied(without(bytes, numbers.at(-1)), lengthUs, first), /Invalid data/, name);
  }
});

test('a decoder outside learns where an edit list goes on elsewhere, and whether it can start there', () => {
  const read = (film, lengthUs) => {
    const job = open(true, film, complete({ parts: [{ startUs: 0, endUs: lengthUs }] }, lengthUs));
    const packets = [];
    for (let step; step !== STEP.DONE; ) if ((step = job.step()) === STEP.PACKET) packets.push(job.packet());
    job.close();
    return packets;
  };
  // Of the key pictures at 0, 2 and 4 s only the first is an IDR picture.
  const keys = read(blob, 6 * S).filter(({ key }) => key);
  assert.deepEqual(keys.map(({ clean }) => clean), [true, false, false]);
  const secondOf = ({ data }) => 2 * keys.findIndex((key) => Buffer.compare(key.data, data) === 0);
  for (const [edits, standAlone, from] of [
    [[[400, 0], [400, 1200]], true, [0]], // both from the same key picture
    [[[400, 1200], [400, 0], [400, 1000]], true, [0, 0]],
    [[[400, 0], [400, 3000]], false, [2]],
    [[[400, 4400], [400, 0]], false, [0]],
    [[[800, 1600]], true, []], // a single one, with a key picture in it
  ]) {
    const name = JSON.stringify(edits);
    const film = new Film(new Uint8Array(withEdits(blob.bytes, edits)));
    const reader = ff.openReader(film, { audio: false });
    const { severalRanges, rangesStandAlone } = reader.config(0);
    reader.close();
    assert.deepEqual([severalRanges, rangesStandAlone], [edits.length > 1, standAlone], name);
    const lengthUs = edits.reduce((sum, [ms]) => sum + ms * 1000, 0);
    assert.deepEqual(read(film, lengthUs).filter(({ anew }) => anew).map(secondOf), from, name);
  }

  // The browser gets the headers of the first clip alone, however many ranges there are; the second may have the same.
  for (const [edits, change, standAlone] of [[[[400, 0], [400, 1200]], undefined, false], [[[6000, 0]], undefined, false], [[[6000, 0]], (entry) => entry, true]]) {
    const reader = ff.openReader(film(twoClips(withEdits(blob.bytes, edits), undefined, change)), { audio: false });
    const { severalRanges, rangesStandAlone } = reader.config(0);
    reader.close();
    assert.deepEqual([severalRanges, rangesStandAlone], [edits.length > 1, standAlone], `${JSON.stringify(edits)} of two clips`);
  }
});

test('looking up cuts in one reader keeps the B pictures read past a cut, and can go back or jump ahead', () => {
  const reader = ff.openReader(blob, { video: false, audio: false });
  const cursor = { latest: [] };
  try {
    const cuts = [0, 1, 40_000, 40_001, 2_985_000];
    for (let cut = 3 * S; cut <= 4 * S; cut += 13_000) cuts.push(cut);
    cuts.push(3_999_999, 4_000_000, 4_000_001, 3_960_000, 120_000, 5_930_000, 6 * S, 6 * S + 1, 1);
    for (const cut of cuts) {
      const next = Math.ceil(cut / 40_000) * 40_000;
      const before = cut === 0 ? null : Math.min(next, 6 * S) - 40_000;
      assert.deepEqual(reader.nextTo(0, cut, cursor), { before, after: next < 6 * S ? next : null }, String(cut));
      assert.ok(cursor.latest?.length > 0 && cursor.latest.length <= 17);
    }
  } finally {
    reader.close();
  }
});

test('at a change of parts the decoder can already look ahead to a third', () => {
  const what = complete({ parts: [edit.parts[0], edit.parts[0], { startUs: 2_985_000, endUs: 4_015_000 }] }, 6 * S);
  const job = open(false, blob, what);
  const bounds = { fromUs: 3 * S, untilUs: 4 * S };
  try {
    for (;;) {
      const step = job.step();
      while (job.pull());
      assert.notEqual(step, STEP.DONE);
      if (step === STEP.PART) break;
    }
    assert.throws(() => job.cut(3, bounds));
    job.cut(2, bounds);
    assert.throws(() => job.cut(2, { ...bounds, untilUs: 4_001_000 }));
  } finally {
    job.close();
  }
});

test('narrowing a cut on the way to the next part keeps out both neighbours at quarter speed', () => {
  // Leave 15 ms of magenta at the start and 15 ms of blue at the end of the green part.
  const what = complete({ parts: [edit.parts[0], { startUs: 2_985_000, endUs: 4_015_000, speed: 0.25 }] }, 6 * S);
  const job = open(false, blob, what);
  const bounds = { fromUs: 3 * S, untilUs: 4 * S };
  let cuts = 0;
  const colours = [];
  try {
    assert.throws(() => job.cut(0, bounds));
    assert.throws(() => job.cut(1, { ...bounds, untilUs: 5 * S }));
    for (let step; step !== STEP.DONE; ) {
      step = job.step();
      if (step === STEP.PART) {
        job.cut(1, bounds);
        cuts++;
      }
      for (let frame; (frame = job.pull()); ) {
        colours.push(frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16] > 128));
      }
    }
  } finally {
    job.close();
  }
  assert.equal(cuts, 1);
  assert.equal(colours.length, FIRST + 103);
  assert.deepEqual(colours.slice(0, FIRST), Array(FIRST).fill([true, false]));
  assert.deepEqual(colours.slice(FIRST), Array(103).fill([false, false]));
});

test('starting in the last few milliseconds of a slowed part holds its last picture', async () => {
  // The first blue picture starts at 4 s. The cut leaves 15 ms of it, so the part ends on green.
  const what = await withPictures(complete({ parts: [{ startUs: 3 * S, endUs: 4_015_000, speed: 0.25 }] }, 6 * S),
    () => ({ video: 0, streams: [size], durationUs: 6 * S }), (_, us) => ({ before: us === 3 * S ? us : 4 * S, after: us === 3 * S ? us + 40_000 : 4_040_000 }));
  const parts = jobParts(null, what, size, { fromUs: 4_020_000 });
  assert.deepEqual([parts[0].startUs, parts[0].untilUs], [4_005_000, 4 * S]);
  const job = ff.openJob([{ blob, decodeOutside: false, sound: false }], null, {
    ...size, parts, video: true, audio: false, encodeOutside: true, videoBitRate: 0, audioBitRate: 0,
    videoFilters: videoFilters(what, size), audioFilters: '',
  });
  const colours = [];
  for (let step; step !== STEP.DONE; ) {
    job.hurry(null, { lostUs: 0, nearUs: 500_000, costUs: 70_000 });
    step = job.step();
    for (let frame; (frame = job.pull()); ) {
      colours.push(frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16] > 128));
    }
  }
  job.close();
  assert.deepEqual(colours, [[false, false]]);
});

test('FFmpeg skips a part whose first picture would arrive after it ends', () => {
  // 25 pictures lead up to the green part, which lasts 0.9 s, and ten to the blue one, which has the time then.
  const { frames, decoded } = slowly([[0, 1.6], [3, 3.9], [4.4, 5.4]], 100_000);
  const blue = frames.find(({ colour }) => colour === 'blue');
  assert.equal(decoded[1], 1);
  assert.ok(blue.cameUs <= blue.dueUs && blue.dueUs === 2.52 * S, JSON.stringify(blue));
});

test('FFmpeg counts the pictures that lead up to a part, since they may come unevenly', () => {
  // There are nine a second on average. But only two lead up to the blue one at 5 s, and 30 to 1.2 s.
  const blue = slowly([[0, 0.4], [5, 5.8], [0, 0.4]], 100_000, uneven).frames.find(({ colour }) => colour === 'blue');
  assert.ok(blue?.dueUs === 0.4 * S && blue.cameUs <= 0.7 * S, `shown: ${JSON.stringify(blue)}`);
  assert.equal(slowly([[0, 0.4], [1.2, 2.6], [3, 3.8]], 80_000, uneven).decoded[1], 1);
});

test('the silence of a part that is given up comes a little at a time', () => {
  // 22 pictures lead up to its first one, which takes longer than the part lasts. All at once an hour of silence would take 1.4 GB.
  for (const from of [0, 1.9]) { // where a cut follows and where the silence goes on
    const { decoded, most } = slowly([[0, 0.4], [0.9, 1.9], [from, from + 0.4]], 200_000);
    assert.ok(decoded[1] <= 1 && most <= 0.25, `${decoded} decoded, ${most} s of sound at once`);
  }
});

test('pictures that no more room is left for do not hold up the sound', () => {
  // Each takes ten times as long as it lasts. So 64 MiB of them wait after 2.4 s, and there is no other key picture to go on with. The clock
  // begins with the last part, whose first picture lies behind 85 MB where there are two.
  const bytes = brotliDecompressSync(Buffer.from(HEAVY.join(''), 'base64'));
  const heavy = new Film(new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.byteLength));
  const costUs = 400_000;
  for (const parts of [[[0, 4]], [[0, 0.4], [3.4, 4]]]) {
    const job = open(false, heavy, complete({ parts: parts.map(([from, until]) => ({ startUs: from * S, endUs: until * S })) }, 4 * S), true);
    let [now, samples, late, left, seen] = [0, 0, 0, parts.length, 0];
    for (let step; step !== STEP.DONE; ) {
      const inHandUs = (samples * S) / SOUND_RATE - now;
      late = Math.max(late, -inHandUs);
      job.hurry(null, inHandUs > 0 ? { lostUs: now + 2 * costUs, nearUs: now + 2 * costUs + 500_000, costUs } : { costUs }); // else it stands
      step = job.step(inHandUs < 400_000);
      if (step === STEP.PART) left--;
      if (step === STEP.MORE && ff.cell(0) === 1 && left === 1) now += costUs;
      for (let sound; (sound = job.pullSound()); ) samples += sound[0].length;
      while (job.pull()) seen++;
    }
    job.close();
    assert.ok(seen > 0);
    assert.equal(samples, Math.round(parts.reduce((sum, [from, until]) => sum + until - from, 0) * SOUND_RATE));
    assert.ok(late <= costUs, `${JSON.stringify(parts)}: the sound was ${late / S} s late`);
  }
});

test('a key picture outside a cut cannot replace pictures inside it', () => {
  // That of 4 s is to be decoded before the last pictures ahead of it, so the file has it among those of the part. It is green from 3 s on.
  const { frames } = slowly([[2, 4]], 60_000);
  assert.equal(frames.at(-1).colour, 'green');
  const last = slowly([[0, 0.4], [3, 4]], 25_000).frames.filter((f) => f.dueUs >= 0.4 * S);
  assert.ok(last.length > 0 && last.every((f) => f.colour === 'green'));
});

test('FFmpeg leaves time to start the next file before the cut', () => {
  const { frames } = slowly([[0, 1.6], [4, 5.4, 1]], 100_000);
  const blue = frames.find(({ colour }) => colour === 'blue');
  assert.ok(blue.cameUs <= blue.dueUs, JSON.stringify(blue));
});

test('behind on pictures, FFmpeg leaves time to decode the next part from its key picture before the cut', () => {
  // The first part has no other key picture. The second starts on the blue key picture at 4 s, or six pictures behind it.
  const cut = 1.6 * S;
  for (const startUs of [4 * S, 4.24 * S]) {
    const what = complete({ parts: [{ startUs: 0, endUs: cut }, { startUs, endUs: 5.4 * S }] }, 6 * S);
    const job = open(false, blob, what, true, true); // the silent film gets a sound track as in a join
    const costUs = 100_000;
    let decoded = 0, now = 0, first = null, samples = 0;
    for (let step; step !== STEP.DONE; ) {
      if (now) job.hurry(null, { lostUs: now + 2 * costUs, nearUs: now + 2 * costUs + 500_000, costUs });
      step = job.step();
      if (step === STEP.MORE && ff.cell(0) === 1) {
        if (++decoded === 8) now = 0.4 * S; // playback is under way, with the pictures already behind
        else if (now) now += costUs;
      }
      for (let sound; (sound = job.pullSound()); ) samples += sound[0].length;
      for (let frame; (frame = job.pull()); ) {
        const [blue, red] = frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16] > 128);
        if (blue && !red) first ??= now;
      }
    }
    job.close();
    assert.equal(samples, Math.round((cut + 5.4 * S - startUs) * SOUND_RATE / S));
    assert.ok(first !== null && first <= cut + 500_000, `from ${startUs}, first blue picture at ${first}, cut at ${cut}`);
  }
});

test('seeking back in an AVI whose reorder delay rose keeps the first part on its original times through readVideo', async () => {
  // 17 grey 32x32 H.264 pictures (25 fps): first 4 have reorder delay 1, later 13 have reorder delay 2.
  const growsH264 = Buffer.from([
    'AAAAAWdkAAqs7JbARAAAAwAEAAADAMg8SJTgAAAAAWjvjyyLAAABZYiEAK/+9nN8CmtOYJUsVZj/AAAAAUGaKGIV/4ejf/+OKxUrZTBiw+Fe0QEiDsAAAAAB',
    'AZ5EEK9awQAAAAFBmkxiFf+Ho3//LKZrkleYGJIgJEHYAAAAAWdkAAqs2UlsBEAAAAMAQAAADIPEiWWAAAAAAWjq48siwAAAAWWIhAAv//72rvzLKsF+lSzV',
    'hU+BAAAAAUGaJGxC/783+VAf/+P7L8FpkCCZ4AAAAAFBnkI4hf9VwQAAAAEBnmE0Qr9awAAAAAEBnmNEK/9awQAAAAFBmmheoQUmUwhf/783+VAf/+P5l8Fp',
    'kCCZ4QAAAAFBnoYFESwv/1XBAAAAAQGepTRCv1rBAAAAAQGep0Qr/1rAAAAAAUGarF6hBSZTCFf/vIfyKD//j9l79EJtMA4AAAABQZ7KBRUsL/9VwQAAAAEB',
    'nuk0Qr9awAAAAAEBnutEK/9awA==',
  ].join(''), 'base64');
  const dir = await mkdtemp(join(tmpdir(), 'skip-avi-'));
  let avi;
  try {
    await writeFile(join(dir, 'grows.h264'), growsH264);
    execFileSync('ffmpeg', ['-v', 'error', '-f', 'h264', '-r', '25', '-i', join(dir, 'grows.h264'), '-c:v', 'copy', join(dir, 'grows.avi')]);
    avi = new Film(new Uint8Array(await readFile(join(dir, 'grows.avi'))));
  } finally {
    await rm(dir, { recursive: true });
  }
  const want = Array.from({ length: 17 }, (_, i) => (i + (i < 5 ? 1 : 2)) * 40_000);
  const reader = ff.openReader(avi, { audio: false });
  try {
    for (let pass = 0; pass < 2; pass++) {
      if (pass === 1) reader.seekVideo(0);
      const got = [];
      for (let picture; (picture = reader.readVideo());) got.push(picture.ptsUs);
      assert.deepEqual(got, want, `pass ${pass}`);
    }
    reader.seekVideo(want[4]);
    const tail = [];
    for (let picture; (picture = reader.readVideo());) tail.push(picture.ptsUs);
    assert.deepEqual(tail, want.slice(4), 'seek to part 2 keyframe');
  } finally {
    reader.close();
  }
});
