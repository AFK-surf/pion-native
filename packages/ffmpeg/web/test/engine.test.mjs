// The engine in a real browser: `node --test test/engine.test.mjs`, after build.sh. Needs Chrome, ffmpeg and ffprobe.
// The inputs are made here with FFmpeg's own encoders; the H.264 one is an export of the first test.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { createServer } from 'node:http';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { basename, join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { gunzipSync } from 'node:zlib';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { complete, editedSize, LATER_US, uprightSize } from '../src/edit.js';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });
const S = 1e6;
let dir, server, chrome, page, withCard;

// 6 s of moving bars and a tone that gets higher each second.
const SOURCE = ['-f', 'lavfi', '-i', 'testsrc2=s=640x360:r=25:d=6', '-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*t*(300+100*floor(t))):s=44100:d=6'];

// 50 pictures, each lighter than the one before, in H.264 with B pictures, which no encoder of FFmpeg's own makes.
const IN_ANOTHER_ORDER = [
  'H4sICEBxLWsCA2IubXA0AGNgYFBIK6ksyCzOz2VgYGIA0UBslFiWbJhbYGLIwMDalZufX8bAwJCTW5aRwoACmF8wMLBfYGBkACEEYERVhc53YMALmBgYWLaWFCVmA9kxJdlgO5kxTQPa',
  'y4DfHqz2LgDiBDBXJTWlpBhIy6TmFJcgdIDMZYHqZdHNTclMBDIUclPQ/W4ExCkMoUfAHN2MlJwimExZZkoqssowID/fIzEvJScVpIb5Rm5mXhqQIVKWCzYU2ZkqKRA5mZSi1DQkb/CU',
  'FuUoQNjMM4pLknKA7APFJcUpSGo2gCINR1CAPJ7A4AGkPWAqRH2A6s0M9Qwt9QwNDBVyMpMqjMxMkHRI/P8PJM2AqpwZUxh4/j9kkEoH0mvKBLnMDriAIoUFRJywCVgm2MDIwJrxwrn/',
  '9N8fP0B6BQoSiwug7gBhkaSSImgg832AmV9cAo4AmHuNwHEP9DvQXzBxZqicKBBrApkTkhF6DCByLFD9XAyofJi5THSS54AmXiaGkeEuFlhcJSPFITQewfQdoFwVWo4BpU9hIOYFpWko',
  'lgUlCqgYCMuh8RXQ+EpIbCMqmKdIonkgvkhxSXI+wt+su4B0YmlKCaiwiMxNBdMgoIhcMAALk6LEgoIc5GypkwkpfVRWluTngzN+IlgzOMCBOTQNmEPNgRnUGMjlSCtKBZYszEdygYpA',
  'pU5qRyMD7/9/3z78YzVzVAmYLnj2xVxj+f2iO/amBf+c9EBbbznTjFUMMg2MFhwCO4Ea+B1ncUrcsGNxMf//b3kL43GgEKfjPIE+xXqGz40gCxjnSfgKrGcMhrJvTYCwJR1nSQm9YuEQ',
  'EOvIkWdSkWdi4MiHm8DlOE+xuyP+P8QITsZ5mt4u2v/B+kCcmypQjpTjLG1hsCHXQKa4yDMpMLQhm2LUmSSOMMXKM5ALborVzSVQU2QcZ9kIWjUysbBu3bpImv3ARPYDHQxMkv//zRNg',
  'Owsxx7nzEZI53p4XEeZ43+iEcuQcZ/lcrIKYAzLo4BN5dmDQMon+/2fhIGUACZkQjxmt9TC9MTNWQvXqpXY0NDDy//veuN/oZPOWNdPl55VfOnXm8znn43WSX1s3qnuo7yra5ejg4sBY',
  'wnafByngj2AJ+AaiA75FnimB8oAHmYI14BtICviV7AcWwAL+DAkBL4sS8PLMHyqZPwBrCsV4ULgbEgr3RgYWe3C4n9p66rXq8edzv2zabPN5wsf7bbWJOZ6XON/NWTchQFCAIZZx+2FE',
  'uLO2GMPdSUaCPyLPtIAj/v+/ng1sT0kId6AhWsHQcK9hEXJwdIClLgCmyiuedgkAAA==',
];

// 225 pictures (9 s at 25 fps, 64x36) in open-GOP H.264 (-g 50 -bf 2): frames 0..74 (0..2.96 s) are magenta, frames 75..224 (3.00..8.96 s) are green.
const OPEN_GOP_CUT = [
  'H4sIADBwMGsC/+2Xf3AU5RnHN4nEGECDomKLsJBMjZJcdi8xJIG1HiE0FlDrDDiI9rK3u5dbbvd22d0kF6oNdmCaztgqTssQlMuUSgVR649R/DEKKlPo2I7OSBUGHMExjr8VbTrIGK7P',
  'u7uXPC8vMvUPOuOUm7t933f38z77Pt/nfXaf4ziOT3q9tu5aJscVc6SFX1TuVkTTbhA5bvx607K6OY4zzO6UylGfkg84rrKaK+LId+xTRFMnj6/lTvsp5rjylzxHTkP/Vi/t37OEtQb3',
  '5U5/n1Pelxyq/GGVpnoutFM1w/XGZhC754Rzy5tNVZehw5vqyb5HgXmZW7LbH9SmVMMpXOnWVQ2TS2FstcsZ1dAIc957pp5JQmdyt+kbxcusUoNrU1VHSyI3JnQ5Bh/0z3vA9RIG9He5',
  'nqsi5jEStG+RgjhexbVD214gLl4EfKMYEZsjoiDyhp7IRhsb0Iwp+TwcG4FqLVK58vwR7rJOaB8+ML9vsKiCBIUcSvijM5d1FHGlqY/fXThz18ixY2RuhS27drgO8puc8JxQ5PN/V7Dv',
  'en4ACus94sceNAC/CufHhddAbY74uh5+eyFA+5WxuQMBc05opyzcRMX/p+PSsC0+q8dZPc7q8f3SYyo8+xT0TAyfi6Qt2QDXVqHnM3levgntRPJ+CH8XkQfs96xfF7aTzrAfM8l76Qza',
  'j/yP/DjT/bN+fLf+ZNdTrLGcHf9XaOUu1SOF4zJT81vymYGLRCgsHdm2DVyi1ehBJVq1zbMsvwiU/cl+MQfVWhKqtdlQrNXDsCzpaFBlVqRMgOBB8HDpuHx+66G2D194/0D7jvU1+/kD',
  'lZ99Tio6vpZXLEfjReg69aLQxNeLmticbIYL7REA6hbf2PaT2gY+trQVSFVT4EKrZfcaWtLjo4JQXxsVovVwMuV5dktdXU9PT4TUuJYhZyKW01lH7hJJeaYBjGV7upVxW3hFTsiKJPJQ',
  'x0r1vKolDEtJS2KL0CLwckY2el1NErL1LUJWFOt5U5NSWpZ3uxLQm83bbi9MhWPcUSUxIsAkOPCmntXUOLEowoy4I2c6NUls5JWUY5lyHKaKvOdohqG70GvKNqmKBx1lpSkJsARZXWVl',
  'NCkq1ogin5RdL267ad0mRGBgpR23kklX86TaKO+lHJhBDBmWlZZTMIiPnXMNXdHGTgh8xvHvoeim7JF16BlPcwwZIDifMLocuTeuWKYtezBWQCL4i6NnwASAjkyYpCObmitF+UTc7oW+',
  'rvp9WZVtMicRT+gyuRPsHM33q0fTO1NeAnqWrWXinZY9etKGqWmtF2xLVwthLw7/O6RoI+8qWkZTuohN/95EUEdzUzB2lPios1IDGUuKk+RNqN414hQMpGhTROBXElckIdIIXZvY9Vs5',
  'KzU2Q8f1NFtq4HUbQgTbASIItuSVEH0SS241eRhr/Wu4OfkT+/Svaiqv2fLgwKJX7xgq7Xt+R+Kjf1z57tCNv9rzEvmvFNtYabTuHBkmeVYWy8Wya/tmkZQoK8olVszbOasD+hfENiav',
  '2xpLDSwq68mPDJPXYXkst6ZtUs2sfAHeQmA5gLcBbNDwnraLCdwRwB8gy58w8GA5hgdnjcH31bHw4gAOljGYGVvGfQ6CJwTwPZTlxxH8FAu/QcH/QvAxBs5dgpeRm43UmMPCyyh4FVLj',
  'l6x091PwCwj+I2v5HQo+jOD3WOmKKQcrkYNXsHAbpXMSwStY6fopy9sQ/AgLv0rBnyD4C1aN8ykH6woOjistLdrtb/tY/12rW/MnDi7/qmbh69uFx7+ZNPfj4Ve216UPqz96+/KKw88+',
  'E0z92fzQzMTYxiW3D7QtrpmTH00DN/vrvikVAfh7FMsNKA1CxZ+m0uAtBB9kw/M1JeIP0M6eFsJWfmRoS6DLXAq+DcExBD8QwH0UvBrBa1jLmynFX0GK72HhIUrxUuRgObOMXDWV59cV',
  '4GmxjYsXbp1XsXzGayVfzLzz2LnVl3O88ONiblScCbFc2p87HOezwey70K3uYXfCo9S6XkNb/Q1W+KOUPBcieS5hN2QDBS9B8DI2L3ooeAOC72fh5yjhDyLh32HhEUrLacjBYlYNnoJj',
  'BcujeTEj1r+OC/Ki+vBVe4YW5FcsPFVaKCgtOkfTYmKQFmtJWkwKwD+j6DzEpsXeIC3C9XyI4E9ZwcdTstQgWQRWluspwS0kuMtaXkfBTyD4aRbeR8HDCP6aFfxSavs1oejMZeFbqOj8',
  'AqnRx8KbKPhFZHkzC++i4CPI8hDrYAnlYBXSuZrVeQEFdyI10qzl31DwQwh+lIX/TsGfomUcZR28gHJQQGo0sPBNFOwybwfIgk2rT5cFzwYz/zA/tAJZMHByFuxAWbAfrecQWyMdx1kw',
  '+EPk6XRWcInKgp8jDeexcAcF34ksr2UF/xMl+G4E72Utv09t7HORg+PZ5+qVFPxTBF/PwgYF/xbt1XVsKP9ChfJ1ZHkfC39JqXERku5S1sGrKXgpUuMWFs5S8ACCN7E6P0/pfAjBu1j4',
  'BOXgdKRGCSvdDEq6eUiNBawaKgWvPdW7YDP3X2TBgygLtp9cIv0NZcFHaD2fhVmAapMJuEQarEWyiGy5cQMluI1C6bHwvRT8JIJ3sPA/KfjfaBnHGTg3hYpOM4qOFMKd+W/u7g/g5ZTg',
  'tyO4I4Rvzh/XHwvgHGV5pw//B9AriwEmHAAA',
];

// 18 pictures, 2.2 s apart and each lighter than the one before, in H.264 with B pictures as well.
const FAR_APART = [
  'H4sIAAAAAAACA2NgYFBIK6ksyCzOz2VgYGIA0UBslFiWbJhbYGLIwMDAkVaUmsrAwJiTm5JYAuQrpXa0MIj///f9yvYzm95W1G3jXvF90Zyexnc8koGLahr3VrudBarid5ylnPygjkmQ9f+/W8sWOwCF',
  'OB3nOVo07WcocQRxGOclZTnGM5SAZCQcZ6WZcjhxu9ixP1BSqGMSYBEH6wIp5Hac16IXaBD+H65vaR5IH4gj6Thrpe8KJ4HoIHnmD4IC9owcDE1wjTyO846rTHGJEf0PsQSo80UezEagzjcInRPsGQVQ',
  'dM7nQtU5XxtJ52x9dJ33/11bOhuq0xemE+La+Xlw10o5zi6E6zRy+MPDIPIh/D9IK9SSCXpQS5jP5ObnlwEFc3LLMlIYUADzCwaGSQ8YGBlACAEYUVWh8x0Y8AImoLnSJUWJ2UB2TEk22E5mTNOA9jLg',
  'twervQ5wB6ikppQUA2mZ1JziEoQOkH+EoXqZJuemZCYCGQq5Keh+t2tg4NRjCD0C5uhmpOQUwWTKMlNSkVWGAfn5Hol5KTmpIDVMdrmZeWlAhkhZLthQZGeqpEDkZFKKUtOQvMFTWpSjAGEz/isuScoB',
  'svcVlxSnIKlZB8ooOIIC5GkHBg8g7QFTweMDVK+Qk5lUYWRmgi0iJP7/B5ImQFXOjCkMXP8fMoinA+k1N1vUDriA4oSFgUHewcZjWgYjA1vGy4pPJzb8/fEDpFOgILG4AOoKEBZJKimCBbE3lFYoLgEH',
  'PzTKGQQZGDobIOp5QLQI0HfFSL4B4YpkhB5esBgoqkA0kxrUHKgZlPIZ50DdAubLAN2SjOYWISgdA5SrQgo1kDjIMGGoG0FYBlQIQdmyoPAhwJaD0sAwSM5HstcAiG1LU0pASdI0NxVMg4AicvIDJtmi',
  'xIKCHOSo5MgEpnEAGQfGsGAFAAA=',
];

// White, grey, red and blue as BT.709 has them, side by side, in HLG: VP9 with 10 bits, for the same reason.
const FOUR_IN_HLG = [
  'H4sIAAAAAAAC/5Nyvb94vlNbI6PTdyD+1Mji9LmRw6mppTw1KdepvZHJqbWRSSK4IZ2RAQSYvAR9Z5fs8t3dHby6RdRzZVrwmsaFEJ5YyLpsIO+Y7+4eIE8o5HB68JomRgUIVyZ4N1CyicnkDcQchk',
  'gGWgGQqxZoXd/YzO/k4NvQ4pNYlhbuCKZcOjsc+h3AikCOvboO6haf642MxUc7oPoZ5zQyKG2d01yal9LRyNDWGhYfFmDZ3Mio/Li5hfv1IYYHczc0MTLsanSY1cgUumFC6K5GodCNjZyhu4F4ZyMj',
  'yONXiosvJh/oTkaYmX5ijuvidlc/Z38X1yCX9n6gc5IVcjKTygoqdMsKLNNPLHRd3OESGuQY4unv59I+2cDACoQM9QxggEHeeVupw9bnjQyLrzQyMDRM8mx2CmD/wfibQUaIj4eHgUEigYEh3f7//9',
  'wKibmPA////xr3ZraG/P//19cZ/geCkhKg3P+v/zbJRp/8/P//yYnRINHJMx///88nG72GYfHURoYTDNMYHCbNYXBlYGAGmhalcAAkzDgBKuySgCzMFIFVNbMCVNj5AFwYFPsTd/dvbmTY3gVMZR+b',
  'GCs/NDIDAPc7BPF6AgAA',
];

// Four white pictures of 64x64 in HLG as AV1, which this FFmpeg cannot decode and has no encoder of its own for.
const HLG_AS_AV1 = [
  'H4sIAAAAAAAC/31SzUrDQBCeJFVqUay1h4JFIvQggmCLHoWCIEW86knQbTbR4G4TkjWop3r1DUTfQfCkB0HFB+gbePDiW9SZtLVr/RkymdlvZud3AcD21Fnox4EEMIEkS1aqKGsyXK0CWCUZBAkACJ',
  'kccfhG1geyDQbQNyTju9fouQ7/konfoYrYMep76jjNaf2Mhnnh/zy/5q1/FVBxuYpRll0Rq+GNftz0rvEmuc9QsSUf7X2RYNh5TQ/LR1xEA0vic1f33MVz0GAtLlzyMS6l3/JQKSYyDaqXWeE9W5lH',
  'rqe1MXkSCbunG1uxagrUX2IVc83njhb3xyio6To0UDYGHtPbLHFs4TdZIJdZUv1xo9Tt4n8OTRsXsA25KVrObfd6f6lQKWTxkPN8V6SZZp1ARC1HnMIEFJCR8iGLw34lxMWmivpjtgadlWKVrmBQcQ',
  'aA4kIRO9Nx4jJizgiW6csK2s61ygmfp7I0xphOoK2Z5rB+whWtd026qSRa0FeJ649YGAp9LFm/916yXuTSnvclZ2pkOLWpPNy3wcSXZj28m7WZFeupDbD5CITZMN9BaOwZ6xzvINRG6CqP0LiZyQyh',
  'm4NP0MKxxZ8DAAA=',
];

// Saturated 1000 cd/m2 red, yellow, green and magenta as BT.709 has them, side by side, in PQ BT.2020: 10-bit VP9.
const BRIGHT_IN_PQ = [
  'H4sIAAAAAAAC/5Nyvb94vlNbI6PTdyD+1Mji9LmRw6mppTw1KdepvZHJqbWRSSK4IZ2RAQSYsgR9Z5fs8t3dHby6RdRzZVrwmsaFEJ5YyLpsIO+a7+4eIE8o5HB68JomRgMIVyZ4N1CyiSnkDcQchk',
  'gGWgGQqzZoXd/YzO/k4NvQ45NYlmZmqGeuZ2hgHO6IwnXp7HCohGgCOf7qOqjbfK43MhYf7Sh9+SutTmB2/pxGBqWtc5pL81I6GhnaWsPiwwIsmxsZlR83t7B+fcjwYO6GJkaGXY0OsxqZQjdMCN3V',
  'KBC6sZEzdDcQ72xkBAWEQ31x8fzkAw3pJ2a6Lm539XP2d3ENcmlHcUxx8a3kA93JCGvTTyxFVjwDqDgZqNjQEqjaUCEnM6msoEK3rMAy/cRC18UdLqFBjiGe/n4u7ZMNDKzASM/EAAoY5J23lTrMfN',
  '7IsPhSIwNDwyTPZqcA9h+MvxlkhPh4gD6OqO3/8WalLHu8BwNDRcfUi0Xboi5v3bkkK87XQvnCg/87Vc+sDmWcvz5uwvX7UffzsxWXF5qeiCl498WTP7xxweIpjQwpDNMYHCbNYXAAJhEGhiiFAwwg',
  '0RPYRBl1MERBqWPi7v7NjQzbu4Cp8GMT49YPjcwA7rsb0poCAAA=',
];

// Four green (#00c800) pictures of 64x64 as AV1 with no container colour box: one untagged (BT.601 YUV) and one tagged BT.709 in its sequence header OBU.
const AV1_UNTAGGED = [
  'H4sIAAAAAAAC/31SP0vDQBR/aaKW4lDRwaFDqkUcVJpaFLeCIEVcHBQERa69BIN3JiRnQCddnRxcRD+AguBXqODiol/D0W9Q310Te9Y/x7289373/r8AgO2Jk9CPAw6QA8lJUnWQ13hYdwDMGR4ECQ',
  'AwnhxQ+HbMdwDjEgyQt3+M71aDegP+PTm8myIihyjvikOV0/wZDfPC/3l+zdv4KqDiUhEjL7ksFn2PNK7yNV449QkKNqeDvc8iFWHrWSnzB5RF2UviU1e33EY9aJIjylxpYwjuH3koTCRcBdXLrNDe',
  'W4lGrqe1MXocMTstsB6LFkP5IRYx1Wxu5eL+GIVsugFN5M3MYnKDJO0lZ8FZWXCqjs38Fgn4PEmyEDDZ7covIqvnMAqFglzOY/dm386jVPB8l6k0xZDEYZpT0kRLROlAR/JZrFioYWe1WeqiLfag45',
  'JKiLUHMCvlFXw71bqSeBlpXCOM2Q76/uY2cnJMhVzkDncVl6esLw0XHZEwZPrI5vzen1G5F0GglkKUs+oap+fh9JZxeIuo5r3IlVtvcTTSR1UbL8IdavjTma/3bxd705tT67Wxqtk5A1jrvdhwXURo',
  '6MnSoNsPhIZzltWHrjqf1f/T3LADAAA=',
];
const AV1_BT709 = [
  'H4sIAAAAAAAC/31SzUvjQBR/aeIHRaFiBcEesksFBS1NFcVbQZAe9uguCopMOwkNzjQhGSN6cs978eBFFPa0sHvqfU8Ke9yjf4TH9S/ovpkmdqzax7y8eb/3Ne+9AIDtibPQjwMOkAMpSVJ1UNZ4uO',
  '4AmMs8CBIAYDxpU3hB5iOAcQkGyDMg46XXsF6HkZTDsysicoz3A3Gsapqvs2FdGF3nzbr15weUXSpilCWXxWIQkeZVscZfTn2CF5vT4d6XkAvw+Y9SVtuURZkl8amre35BPWiQDmWu9DFOud/x8FJM',
  'uEqqP7NM+7YSjVxPa2PqJGJ2+sDNWDQZ3ruxiKnm810u7p1RyKbr0EDZyDzmP5GkteFUnK2KU3Vs5jdJwFdJkqWA+V4PvwuIbH+FKchPy+V0ezdHHy0rN4lK3vNdpioVQhKHaVnJxaaI0plO7GXpYq',
  'HmnT3PUgd9sQ0dl1xCrDWEWakso+1ca0zii8izGmPOVjCIN/dRkhMq5C73uaukpA/63nDXEQlDpk9txe//HOVfIgjUXogKVl3jAD0c4CbObw3VSS9y5eI9jk5D06oVC/ATAfz1zN+Hc/7O04+Hbxe1',
  'map5dwGw0zfZcF1AaOze0qDbfwiN5yxrAF3d/Qf4L8h8twMAAA==',
];

// Ten moving pictures of 160x90 in HEVC, which are 96 lines high in the stream, in another order than they are shown.
const IN_HEVC = [
  'H4sIAAAAAAAC/31WBVxUW7efGZQSaelUQCQkpUSkpJWSFIFhgpohhhGQbgEpRURKQgERKZFSGgSUi5TSID3UICkIM8w7qPd3/e5779u/s/basXKv/9nngEAgLiT2roezlzsaBIKAjjlA0mgPWSkQCESJxCAQIBDd',
  'NhoOxYJAJyOEwWVURnU9HYnQr91BGvpQWrVTR27ptpVW+KNOmcdf9cJjGtbtHe5no3yiMzJ9xVXsp8nW1xxVSmZR/nkEOmsuFaukOs5TFkm3G5NLp4tuE2SG3NKr+y198ZIzU3VvKbcZVz8Fc+5s38oY32M0skzK',
  'fcSW7xRu6weFP2lJRhPfY0u4wgOOgjnaFLgEkv0sLlWGRYhhFAZIevkeLwcsMUFGWzto2DQil0E7WIRNhd9Mbk37JWz+LSVD7/3vH5D0H78yOXwIMRPdZE2DcRsoXXnjL7Hdcl90yIxBPG1+EL9GelvoH+7rkjl2',
  'wcg9sMDO5nxDNiS3qkVRDhG6g2ocLlSLjaSIM87VmRImfiuWKZtdrnsc9EBCsppo+Vcgk6Vwf8RQkXuBzSJ00rlN1O3rs7z77LuMh5vZrY2EVLedx6aaWrTzd5ireadttBeMnklkLDt3UK8NJC6czWdy6zuTNWZp',
  'emX1WreEd0pZ3adoF8SYwdbTsCvqSUynUb2C7LCZlcV1uWBM8YZjgST53bbsiDudokKv0XcFq+ZEL6YzIBbmra7JFJJFikxt9NBEJlOv2KmTRzlLaHOy5xq603zFCVtrVUotec6L9N/VW3/eO3b5sYI9Rft1ZorU',
  'WaLtecNuFUxuUlIg7nHlaHdRD7POAdTZJVBjyXL4yvVaB8lAtP1EH96xC+ckpV0b3yK+yRUxTesvKmeijxS7IJrZPkDtyBme9qj8+wM5rL5YeLPY6tC1zawsIgXL3ED8tsqprZAPLUdq9WMHP8qJrjXMryCnqvgy',
  'HvLy47FIwVbNYjYdGCuz8LetSPTIYs1bxEuQtda1C7y3rvT2wyfa6wUgZwRboi2qtT5gcjU3ZfPb4h5eUssnXjSWiyR9yflMwLsV83rQT2bfWbzs8dpkSMPnm3v2uJqEzFmO0WouLaqBsNcbzZakRV6Gx03npSv2',
  'l/ykR2NtCRoW1iN9ySZcVx7N0k8nZbj0T2QPaXVby27aMEs9/8RnomekSeiQqQahHLrAodf9DItXdf0LnqytrHLHW50QRfUtZxfHYC75jMoKsLgOT1ASDoWi+ie35ShSdmiiZjckD90VP296cMnPzmUwTedJoBgS',
  'PiWKbdG6dPfpXKxqRdFUXkMup2R0VUW19JOsjPdlFhSW3CyzZVLS858+XFUhbzqL0M27DNp6p1oQWSXbGg1pMlOBwxX8lz2+JtLm5ftF9dBsePUbiNXeHNwnrwwsw6rdGglNdZiPDOATY283k+Pw9Fczx418MOY3',
  '5BNNbCt+qYc8Ecb5V395iuAXgSuWCF/vlZtiDu7e7D2yr72xNTHNRj7UHxJbZ+1iTLWy9TcoWt5LlxLO85rnrJcyVasyIovrYhyssofOwshaCpSHxy32/PaZL1vfhdgzV8J2CgnFPSgQrtYulHE1mxC9oXRKyqQg',
  '3qJp1PDeM6HQQ5q5re4pnvogizYPwTsH3K/9CzGZxRpN9PsJigxyQ7jDIde4ce5Y4tq9F9QGfRl7HEgwo2hi0VDWzaVRG4GYRMSz7fIsaqXmNI82Cug0z2UO8aVxlVePac77TpeVbvv2OZcLJEcveEkqdIcmU9pn',
  'WGqMLzxCKZtqke8GNULM0eckDZkkZ1ogaOtmw8ZH611VqYPvTK/FWWyK8m3UzFppFQmfhJljm7Zc6FzsOkCFMo1v7RaHEpRtvEpUeZrSiN+QJ2Z9tm0ovswvRXh+mk3S9xxKVYxL6izIMynhB0W+pDiRWbQcTWYX',
  '4Qx+diG8d19+QS89n/+mdTUTfojGIuNjYOiUUopHC2gVkqNqpFAY3ZLOjavMOaitLwxmGHrx6qOS9J29fMeUM1V54fhk5fudVtcUuwgrjR0RKRWbFX9FxPw49BtX/8S2TFD29HGf76s3tQGBwM0QcB9VEH0HY66c',
  'cMWFRLUeBXVDq4BtD432H7TSM0g5V6R7/a1Q/KMMihA4BcWDRbD2/b00J42XfgR+75qR/Yd9LDQuVEVCRkMyRdsYOerauOByZ7bcPVz3Onv+6uqbch4cWxVDdplX2/WPr25HNaM9uS+SDsp+8KNIB/TCkMPTO+aU',
  '7k3KvmE7W+znC21IF4o20lrTjTfvZrWi37+XairIl4FR+fYsB/d8nAVDJbVXUtwWhlOgbQzijBPhj3bewkWMmOeqTOpfuZWYnWyEcQ7uTL/Cme4QuOgZ2CvnGX1g+8/eSktQPFf7rG8rVLoOZnl12narNlTmXvtf',
  'DCOXveDnnTNnsopfWvTBW7DPFYiTuwmQ5nZqK/GROKFoRKqN7ohi8socq2v+Gasbr4fAiYMPdotBzhhNvxfJQjuPJ/Xm5pjHbXJZZ/UO5fKwldReDno+bgzMHyVIHrtMAnMXfnjQGAadCCxRrS9xk2tYmEiCVTKY',
  'NnqO0Rae+V6whWcdO6P1ISIEW/ugLiY3ZHN0uNvaF1c3NRrASycvlRRR3BrgGwQyO/vhcYzlK0xs2QjpFHlPtwoTS5egfIKm76cOsEHkmijwrX0M1FCqm6gpCRVhagmRDCbSpHYm6jISDol33IIfbMXh2LO8rxeW',
  'rwQfTudHiDUHBR6telCi9ZUHy8OPTGcTzEGs/uWIlxEFPYdmrkZzZesZV8nhe2oPb1XFcEACIoRrGfTe5FPvncdtSHZ0NHrtL1wA0SvqJrfrBep3lvNJ969bXfDrlGHWvmeU9H2yONFYjlvKsfscRj5NozPX9eRQ',
  '4VnWjJjuB18uzIg+uxlBzv82fXRmizdMfNA4Me5rv90ynchpVQOlAHNrSbtRkYMU2n7dnO7IEYYqdhYbyOaJieoPB3uGE8aVS7yUg9MO/BZaWBNWp54bPcRCBkGC/2YDpojHsc3HQeL+8/fbyhzmShM2zf7ttU34',
  '7+5TxTS1oocNOV8cukTDle0nuzhSkNNP7Z3xNNbUJFOpc+KUup9oNYK4boawptn1iJlU5Q8uKLdeVPtSmfYyYIcOzwQyqeyimgOv28YfoG1O2UpPLMdZyMP1A9QNnRqyJ01WQ9kbMlu1G57leTumvuRUUaViRfYq',
  '5eiw0Xj70hqfw30qvhCbvR2LxLKuFFN+5kxo+HZOJiKX8wA+aedWJP48slJsFE22KcWEPxtoENegY/BZKl21ZPSqW4gmjkSSsnzrQWslxqGtpW3D5niz51ui7kqoKcW1H87Ca96pQuO64rFh2yHkdOYaNeJ7tlaq',
  'AqHa71mi6DXeqtdN4GXpEl+bdMXvK8moQhOYkI8ooLFg+0Q2LTysc8Dk4nIFPwRJFdAnK6L+wBhtkR29o3Vn9yq7KePUHSPXk5U0vE+Puhnfi6uQ6lNWV5SyE3zLdg6zhndMJ0Jv0BKyEoNQme0f9II/u9cPtnC/',
  'SXbptbQZZCh1CrhpdBvS8ThGP2UB1zgpleNtC9wuUhDwdFS2nXHkCy2Dvb2aTVbSEfvRSXpwQObtaIf6e0pp9Q8fdNepjO/Bmq5ecZCPeh94JsoadjLBUwkN6t46NxQc6eL6PIbeeP0W66GCsnUPf8dl/kw6W7Yj',
  'irvXJ3vAfgephsRIlkvK7hc59nLbMnSvsmXOv2GcnMLGfPm27dPq0uwg/lnI0mk5MZBB4lKC6NX0i8meDxAcm3LE2MOhaT9934FkmxeVcy0IEVu2mUQtY7AB7431gvMzt8zSqarWv6dJ8PhFr5BGe7zwlVeFJjq5',
  'qEler2vsc0kkUu/gj+BOhlQClDC62Gjh8r6UzrQ9TNPMAXXPmbz54frey7w3DGQZUbd9xgo66A0af9wmNAyCeiWrXTc3v4XZjUmz2CMeyZV/v3FqVH9Y33aI9tmPGVNGbUIf8KtcCQJPaxEtBsQktXe/J5JaEtWa',
  'c63ZyirfFFU/YeWxm2MRKcqP6hGwcjSE6A4UCEswdZ/qdBSK5D45yZiCokzwCKHWS2MTC8VyVemZ8dFyR50oo/HjZMUsCmes8yHhotUUpmb5uPmIIzu7w2muqbVHeJRKtHyJvCzYbYg/tYA7c7mZk7TGJpvLSyJZ',
  'b/Wt4TRIFeXhsiXynmMbDupXiSxhAtcjjWVh+57X7+Gdz2uUfjmq3AfCXgTCRg4PA2GrC0//jrvntJy6D6+dxCj1rBjDzrZZboq9p970qWSbfJXg14pxYTznNEKol7N63Y0rBVVRGM43Y5dEYCgqDc96kSJb3Od8',
  'OiX6hhhrHpVXoZc7SMSVJYnL5HGq8IyX3LuGpWjfgTlK5c6PiBrjKV+8xGcfaurR2cBdSNPmky/XQZ+alk+DVXRqdzOuhdWNcciECTRRRRHeN+4qB+8r0l8k2dxsz01MHKp/c1m++0iy5YoJg2z0xzXucOl36x83',
  '2wNMr5iJvQC1azRI5swWd/NKXhYMEQpR7RPrDgMytQYyzRMnTUDDLhnh3J0tVosQ5MN1+LC3WH68n7JkSOkKiSTxRHkC1aKpiOYsuUNn6m0a+Eg6g8Z5pV0I3ysqPNk7dsWuqxvhKvlwtCozcSisWxDBPzw/js0E',
  '3pkJ4DbXqbEgtkuy6UUM2EsiYWyqce+eCintZGx2D1KmPMESqpe1VmjjP2jlsT30MQzqon1z9zNlvBAEOX2X3ctz3CPATg18O43/mYlTu2CBzCoJ/kJ5PSjstOEaWaWKo/DkIlT2vuMKW6SKKjQQ8cBs5YX2DA7G',
  'oe8u/7zumc/O1osJyuI9pyvFAhGU6qRyLX+uoxyegnt10JPxpyv3LxEWwHLGbWdXQfWmFKISyHqX9Xe2Hrtk984i5bu+nM6QjMLAbfjXOXil495BfQ7wFmdMcHrztP2TH6NA24SlmzK0vpgKxa93vjmZC4fRUdD0',
  'cIQVcoarb1ppxX9d1PTK+qsFxuLvQJWJpOyUfa2orDQJ7zwMI2sciVmjfnSYw8ofy7V3bVep2bTIMicmRfpWvk+EmkRFrn3uSBuuqV1N+kdBsIJBIFkkTUggPkPA7haNVJEVQfDqtnMW12BI5NxMgg8llPWAquqG',
  'UPdoyvl37GLVuv0fyiNVrFtqHtpZb3gn0z1dVKwo6PP9GBtgLXQ2RVuiPjrw4aqMavhdEusBr5rLDpVohCVLSYx9jGaqq3C2Lfph7I8nRDLRiNcVQwFT7t6iygmyl4sSi/K6qjd7J9/RKxvj2Es0dxwvdUjo2pur',
  'lQPoyYKAZyCCFsQOlnP9IbjDpqOpMx4kYqwhqQ3/yngy3E+staiFDGHcgOZqTXqSh7tEUtoq23baGV/ScT5HRfPp40JSJleDAR0youIabQWBc9gtI9PU7vOO1RkK1Ptm15zSbbVLpRUIE2HB0+bfXwyUqWiEPjt4',
  'vq77Qunp5uBKlc/pWh/HfJmWMQd15nAD1WDMiUmetyLibRroJSu7GxyaQIAGALwXd0k65S0cIzh3h1KEGYYrZgzsxFRjF890VkHWVNF3LPekwlmeg3odKFlWp0Tw0asAyqsHOGJ88JExUd3SH7gf45NOk0iP7VVB',
  'oBPsaHd3b8AuCu3tBAf9RyNbAgCfBAKDjp9/Gvg/pf49VwX91wYB7GpiMVBXYGyDdf3pk+x/WwP8gv67n//Tb87PC+C4CSDgWC+AcyFQXth/NI7tnvitC6lHw52hwIAPDf937tIAMYPM2n9OxJ3gKMzfO97OcMSf',
  'kubA3F0H6gZHIY5lII5oZzfksbY3+qfRP8MUgP/a44JjEMg/0qC5g0Hx/RpDznthHVDAkN8L6wX/I3AGJ2+Y1P9zFMeJW4N0AK7zt8QZA6g3TE7qopTiRSlJKT6Us4OvtNylPzTYSCSg9wOsaoDB9sDw14nzbIAI',
  'xH3gk0FHlgP4YVMF04BJpGMBsmMJsuOHJ+UJVS6wKa4OBv9rJ4eZD7qFSEnXla4/+YKSkpLvePW4I+PPAzQoNMEtmDcOx7WiRjojUD8TYYK5ozBuMJQvIAD+lRu9B9TL43eix8TsgMX8qiJYxebvBLywPyv894FQ',
  '/wQXIAsc3J/rx8TiBcce2wPx0dPTs7GxAR0wMYL9Y4HyFzZP/Nai+c3Jf2P2b2uQ35zyNz/xZzm4AM+wf3mm/s2VgT2/P44fWD8ZDWwBCIOkA/y4NDUArQB0/HM2DfDc4xh/ZQRz/8OuGEDQO3DsMXat0Iif/Ljx',
  '/4lTANsYqIcH6k+UiDn/ehkEirDu7j9xCP2p/DMBADBIADDyAF5k/geUnxKfMBQAAA==',
];

const piped = async (name, ...args) => writeFile(join(dir, name), (await ffmpeg(...args, '-')).stdout);

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-test-'));
  const at = (name) => join(dir, name);
  await Promise.all([
    ffmpeg(...SOURCE, '-c:v', 'mpeg4', '-q:v', '2', '-g', '50', '-c:a', 'aac', '-shortest', at('mpeg4.mp4')),
    ffmpeg(...SOURCE, '-c:v', 'ffv1', '-c:a', 'pcm_s16le', at('lossless.mkv')),
    ffmpeg(...SOURCE, '-t', '1', '-c:v', 'snow', '-strict', '-2', '-c:a', 'aac', at('snow.mkv')),
    ffmpeg(...SOURCE.slice(0, 4), '-t', '1', '-c:v', 'snow', '-strict', '-2', at('silent-snow.mkv')),
    ffmpeg('-f', 'lavfi', '-i', 'sine=d=3', '-c:a', 'aac', at('sound.m4a')),
    ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2', '-c:v', 'mpeg4', at('silent.mp4')),
    ffmpeg(...SOURCE.slice(0, 4), '-f', 'lavfi', '-i', 'sine=d=1', '-c:v', 'mpeg4', '-c:a', 'aac', at('short-sound.mp4')),
    ffmpeg('-f', 'lavfi', '-i', 'color=white:s=640x360:r=25:d=0.2', '-c:v', 'mpeg4', '-q:v', '2', at('white.mp4')),
    ffmpeg('-f', 'lavfi', '-i', 'color=red:s=320x180:r=25:d=0.4', '-c:v', 'mpeg4', '-q:v', '2', at('red.mp4')),
    ffmpeg('-f', 'lavfi', '-i', 'color=red:s=320x180:r=25:d=0.4,setparams=color_primaries=smpte170m:color_trc=smpte170m:colorspace=smpte170m', '-c:v', 'mpeg4', '-q:v', '2',
      '-color_primaries', 'smpte170m', '-color_trc', 'smpte170m', '-colorspace', 'smpte170m', at('red-tv.mp4')),
    ffmpeg(...SOURCE.slice(0, 4), '-vf', 'format=yuv420p,lutyuv=u=(val-128)*0.4+128:v=(val-128)*0.4+128', '-t', '1', '-c:v', 'mpeg4', '-q:v', '2', at('pale.mp4')),
    ffmpeg('-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*200*t):s=48000:d=10', at('tone.wav')),
    ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=4', '-f', 'lavfi', '-i', 'aevalsrc=0.95*sin(2*PI*t*300):s=48000:d=4', '-c:v', 'mpeg4', '-c:a', 'aac', '-b:a', '256k', at('loud.mp4')),
    // A short beep in the middle of each half second.
    ffmpeg('-f', 'lavfi', '-i', "aevalsrc='if(lt(mod(t+0.25,0.5),0.05),0.5*sin(2*PI*1000*t),0)':s=48000:d=20", at('beeps.wav')),
    // Red, green, blue and white, 2 s each: a picture says when it begins, and nothing how long it stays.
    ffmpeg('-f', 'lavfi', '-i', 'color=red:s=320x180:r=1:d=2', '-f', 'lavfi', '-i', 'color=lime:s=320x180:r=1:d=2', '-f', 'lavfi', '-i', 'color=blue:s=320x180:r=1:d=2',
      '-f', 'lavfi', '-i', 'color=white:s=320x180:r=1:d=2.04', '-lavfi', 'concat=n=4,settb=1/1000,select=not(mod(n\\,2))+gte(t\\,7.9)', '-fps_mode', 'passthrough',
      '-enc_time_base', '1/1000', '-c:v', 'mpeg4', '-q:v', '2', at('stills.mkv')),
    // The same without a word on how long it is, as what is written while it is recorded.
    piped('live.mkv', ...SOURCE, '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'aac', '-f', 'matroska'),
    piped('large-live.mkv', ...SOURCE, '-c:v', 'ffv1', '-c:a', 'pcm_s16le', '-f', 'matroska'),
    ffmpeg(...SOURCE, '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'dca', '-strict', '-2', at('odd-sound.mkv')),
    ffmpeg(...SOURCE, '-c:v', 'mpeg4', '-q:v', '2', '-af', 'aselect=not(between(t\\,1\\,5))', '-c:a', 'pcm_s16le', at('hole.mkv')),
    writeFile(at('order.mp4'), gunzipSync(Buffer.from(IN_ANOTHER_ORDER.join(''), 'base64')))
      .then(() => ffmpeg('-i', at('order.mp4'), '-c', 'copy', at('order.avi'))),
    writeFile(at('apart-silent.mp4'), gunzipSync(Buffer.from(FAR_APART.join(''), 'base64')))
      .then(() => ffmpeg('-i', at('apart-silent.mp4'), '-f', 'lavfi', '-i', 'sine=d=39.6', '-c:v', 'copy', '-c:a', 'aac', at('apart.mp4'))),
    writeFile(at('hlg.webm'), gunzipSync(Buffer.from(FOUR_IN_HLG.join(''), 'base64'))),
    writeFile(at('pq-bright.webm'), gunzipSync(Buffer.from(BRIGHT_IN_PQ.join(''), 'base64'))),
    writeFile(at('hlg-av1.mp4'), gunzipSync(Buffer.from(HLG_AS_AV1.join(''), 'base64'))),
    writeFile(at('av1-untagged.mp4'), gunzipSync(Buffer.from(AV1_UNTAGGED.join(''), 'base64'))),
    writeFile(at('av1-bt709.mp4'), gunzipSync(Buffer.from(AV1_BT709.join(''), 'base64'))),
    writeFile(at('hevc.mp4'), gunzipSync(Buffer.from(IN_HEVC.join(''), 'base64'))),
    writeFile(at('text.mp4'), 'This is no video.\n'.repeat(500)),
  ]);
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] }); // as on machines without a graphics card; `runWithCard` has one that is the same everywhere
  page = await enginePage(chrome);
});

test('loading the core reports an HTTP error once and can retry without the Wasm content type', async () => {
  const bytes = await readFile(new URL('../dist/ffmpeg-core.wasm', import.meta.url));
  let requests = 0;
  const web = createServer((req, res) => {
    requests++;
    res.setHeader('access-control-allow-origin', '*');
    if (req.url === '/busy') return res.writeHead(429, { 'content-type': 'text/html' }).end('<p>Busy</p>');
    res.writeHead(200, { 'content-type': 'application/octet-stream' }).end(bytes);
  });
  await new Promise((resolve) => web.listen(0, '127.0.0.1', resolve));
  try {
    const [message, version] = await page.run(async (base) => {
      const { loadFfmpeg } = await import('/src/load.js');
      const load = (path) => loadFfmpeg({ locateFile: () => base + path });
      const message = await load('/busy').then(() => '', (error) => error.message);
      return [message, (await load('/ready')).version()];
    }, `http://127.0.0.1:${web.address().port}`);
    assert.match(message, /ffmpeg-core\.wasm.*HTTP 429/);
    assert.ok(version);
    assert.equal(requests, 2);
  } finally {
    web.close();
  }
});

async function interruptedCore(type, recover) {
  const bytes = await readFile(new URL('../dist/ffmpeg-core.wasm', import.meta.url));
  let requests = 0;
  const web = createServer((req, res) => {
    if (req.url !== '/dist/ffmpeg-core.wasm') return server.emit('request', req, res);
    requests++;
    res.writeHead(200, { 'content-type': type, 'content-length': bytes.length, 'cache-control': 'no-store' });
    if (recover && requests > 1) return res.end(bytes);
    res.write(bytes.subarray(0, bytes.length / 2), () => res.destroy());
  });
  await new Promise((resolve) => web.listen(0, '127.0.0.1', resolve));
  let tab;
  try {
    tab = await chrome.page(`http://127.0.0.1:${web.address().port}/test/engine.html`);
    const result = await tab.run(async () => {
      const { Engine } = await import('/src/engine.js');
      const engine = new Engine();
      engine.compact = true; // only the opener fetches the core, even after a successful open
      try {
        const media = await engine.open(await (await fetch('/media/silent.mp4')).blob());
        await media.close();
        return 'opened';
      } catch (error) {
        return error.reason;
      } finally {
        engine.close();
      }
    });
    assert.equal(requests, 2);
    return result;
  } finally {
    web.close();
    await tab?.send('Page.close');
  }
}

test('loading the core recovers from an interrupted download within the first open', async () => {
  assert.equal(await interruptedCore('application/octet-stream', true), 'opened');
});

test('loading the core reports a second interrupted stream as a failure', async () => {
  assert.equal(await interruptedCore('application/wasm', false), 'failed');
});

/** The page of the tests in a Chrome of theirs. */
async function enginePage(chrome) {
  const page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    // Everything here is about pictures that are encoded; `copy.test.mjs` has those that go into the file as they are.
    const { open } = Engine.prototype;
    Engine.prototype.open = async function (...given) {
      const media = await open.apply(this, given);
      const make = media.export;
      media.export = (edit, options) => make.call(media, edit, { copy: 'never', ...options });
      return media;
    };
    window.engines = { browser: engine, ffmpeg: new Engine({ prefer: { decode: 'ffmpeg', encode: 'ffmpeg' } }), decoder: new Engine({ prefer: { encode: 'ffmpeg' } }) };
    window.load = async (name, by = 'browser') => {
      const response = await fetch(`/media/${name}`);
      return engines[by].open(await response.blob());
    };
    // An engine whose workers fail when they are told to: `faulty.fail('screen', { fault: 'crash' })`.
    window.faulty = (prefer) => {
      const [engine, Real] = [new Engine({ prefer }), Worker];
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      for (const who of ['screen', 'player', 'exporter']) engine[who].start();
      window.Worker = Real;
      return Object.assign(engine, {
        fail: (who, fault) => engine[who].worker.postMessage(fault),
        told: (who, what) => new Promise((resolve) => engine[who].worker.addEventListener('message', ({ data }) => data.fault === what && resolve(data))),
        counts(who) {
          const counts = this.told(who, 'counts');
          this.fail(who, { fault: 'counts' });
          return counts;
        },
      });
    };
    window.opened = (sounds, by) => Promise.all(sounds.map(async ({ name, ...sound }) => ({ ...sound, media: await load(name, by) })));
    /** An overlay whose image has `pixels` and is of one `colour`, but for a black dot in its middle; as `file`, that of a PNG. */
    window.painted = async ({ pixels: [w, h], colour, file = false, ...place }) => {
      const c = new OffscreenCanvas(w, h).getContext('2d');
      c.fillStyle = colour;
      c.fillRect(0, 0, w, h);
      c.clearRect(w / 2 - 4, h / 2 - 4, 8, 8);
      c.fillStyle = '#000';
      c.fillRect(w / 2 - 4, h / 2 - 4, 8, 8);
      return { ...place, image: await (file ? c.canvas.convertToBlob() : createImageBitmap(c.canvas)) };
    };
    window.bytes = async (name) => (await fetch(`/media/${name}`)).blob();
    window.why = (work) => Promise.resolve().then(work).then(() => 'none', (error) => error.reason ?? String(error));
    window.storedFiles = async () => {
      const names = await storedNames();
      return names.join();
    };
    window.base64 = (blob) => new Promise((resolve) => {
      const reader = new FileReader();
      reader.onload = () => resolve(reader.result.slice(reader.result.indexOf(',') + 1));
      reader.readAsDataURL(blob);
    });
    window.pixels = (bitmap) => {
      const c = new OffscreenCanvas(bitmap.width, bitmap.height).getContext('2d');
      c.drawImage(bitmap, 0, 0);
      return new Blob([c.getImageData(0, 0, bitmap.width, bitmap.height).data]);
    };
  });
  return page;
}

after(async () => {
  await Promise.all([chrome?.close(), withCard?.then(({ chrome }) => chrome.close())]);
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

/** Exports in the page, keeps the file as `out` and says what ffprobe and a full decode find in it. */
async function exported(name, out, edit, options = {}, by = 'browser') {
  const { data, ...result } = await page.run(async (name, edit, options, by) => {
    const own = by.fault && faulty(by.prefer);
    if (own) own.fail('exporter', by);
    const media = own ? await own.open(await bytes(name)) : await load(name, by);
    const progress = [];
    const sounds = options.sounds && (await opened(options.sounds, by));
    const overlays = options.overlays && (await Promise.all(options.overlays.map(painted)));
    const { file, ...done } = await media.export(edit, { ...options, sounds, overlays, onProgress: (p) => progress.push(p.progress) });
    const data = await base64(file);
    await media.close();
    own?.close();
    return { ...done, progress, data };
  }, name, edit, options, by);
  const path = join(dir, out);
  await writeFile(path, Buffer.from(data, 'base64'));
  const { stdout } = await run('ffprobe', ['-v', 'error', '-count_frames', '-show_streams', '-show_format', '-of', 'json', path]);
  const { stderr } = await ffmpeg('-xerror', '-i', path, '-f', 'null', '-');
  assert.equal(stderr.toString(), '');
  const { streams, format } = JSON.parse(stdout);
  const find = (type) => streams.find((s) => s.codec_type === type);
  assert.equal(Number(format.size), result.bytes);
  // It begins again when FFmpeg takes over.
  if (!result.fellBack) assert.deepEqual(result.progress, [...result.progress].sort((a, b) => a - b));
  assert.equal(result.progress.at(-1), 1);
  return { ...result, path, video: find('video'), audio: find('audio'), seconds: Number(format.duration) };
}

// A file that the browser decodes by itself.
let h264;
const browserFile = () => (h264 ??= exported('mpeg4.mp4', 'h264.mp4', {}));

// The same with 720 lines, where all go by BT.709.
let tall;
const tallFile = () => (tall ??= (async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=1280x720:r=25:d=2', '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'tall-mpeg4.mp4'));
  return exported('tall-mpeg4.mp4', 'tall.mp4', {});
})());

let fullHd;
const fullHdFile = () => (fullHd ??= (async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=1920x1080:r=25:d=0.6', '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'full-hd-mpeg4.mp4'));
  return exported('full-hd-mpeg4.mp4', 'full-hd.mp4', {});
})());

/** Mean difference of two RGB pictures, 0..255. */
function difference(a, b, channelsA = 4, channelsB = 3) {
  assert.equal(a.length / channelsA, b.length / channelsB);
  let sum = 0;
  for (let i = 0, j = 0; i < a.length; i += channelsA, j += channelsB) for (let c = 0; c < 3; c++) sum += Math.abs(a[i + c] - b[j + c]);
  return sum / ((a.length / channelsA) * 3);
}

const still = async (path, seconds) =>
  (await ffmpeg('-i', path, '-vf', `select=gte(t\\,${seconds - 0.001}),scale=out_range=pc,format=rgb24`, '-frames:v', '1', '-f', 'rawvideo', '-')).stdout;

const EDIT = {
  parts: [{ startUs: 1 * S, endUs: 3 * S }, { startUs: 4 * S, endUs: 6 * S, speed: 2 }, { startUs: 0, endUs: 0.5 * S, speed: 0.25 }],
  aspect: 9 / 8, rotate: 1, flip: true, zoom: 1.2, center: { x: 0.4, y: 0.3 }, tilt: -7,
  look: 'film', brightness: 0.2, saturation: 0.5, volume: 0.5, fadeInUs: 0.5 * S,
};

for (const [by, codec] of [['browser', 'h264'], ['ffmpeg', 'mpeg4']]) {
  test(`parts, speeds and filters, by ${by}`, async () => {
    const r = await exported('mpeg4.mp4', `edited-${by}.mp4`, EDIT, {}, by);
    assert.equal(r.encodedBy, by);
    assert.equal(r.lengthUs, 5 * S);
    assert.deepEqual([r.video.codec_name, r.video.width, r.video.height, r.video.nb_read_frames], [codec, 360, 320, '125']);
    assert.equal(r.audio.codec_name, 'aac');
    assert.ok(Math.abs(r.seconds - 5) < 0.06, `${r.seconds} s`);
    // The preview shows what the export gives, in each part and in the fade.
    const times = [0.24, 1, 2.52, 4];
    const frames = await page.run(async (edit, times, by) => {
      const media = await load('mpeg4.mp4', by);
      const out = [];
      for (const t of times) {
        const bitmap = await media.frame(t * 1e6, { edit });
        out.push({ size: [bitmap.width, bitmap.height], data: await base64(pixels(bitmap)) });
      }
      await media.close();
      return out;
    }, EDIT, times, by);
    await Promise.all(times.map(async (t, i) => {
      assert.deepEqual(frames[i].size, [360, 320]);
      const off = difference(Buffer.from(frames[i].data, 'base64'), await still(r.path, t));
      assert.ok(off < 6, `at ${t} s the pictures differ by ${off}`);
    }));
  });
}

const OWN = {
  aspect: 9 / 8, rotate: 1, look: 'film', zoom: 1.2, volume: 0.5, fadeInUs: 0.2 * S, fadeOutUs: 0.1 * S,
  parts: [
    { startUs: 1 * S, endUs: 2.03 * S },
    { startUs: 2.03 * S, endUs: 3 * S, look: 'mono', brightness: 0.2, zoom: 2, center: { x: 0.3, y: 0.6 }, tilt: 10, volume: 1 },
    { startUs: 4 * S, endUs: 5.5 * S, speed: 1.5, look: 'cool', fadeInUs: 0.24 * S, fadeOutUs: 0.4 * S },
    { startUs: 3 * S, endUs: 3.48 * S, tilt: -5, saturation: 2 },
  ],
};

for (const by of ['browser', 'ffmpeg']) {
  test(`parts with settings of their own, by ${by}`, async () => {
    const r = await exported('mpeg4.mp4', `own-${by}.mp4`, OWN, {}, by);
    assert.deepEqual([r.video.width, r.video.height, r.video.nb_read_frames], [360, 320, '87']);
    const { stdout } = await ffmpeg('-i', r.path, '-vf', 'scale=out_range=pc,format=rgb24', '-f', 'rawvideo', '-');
    const one = 360 * 320 * 3;
    const exportedFrame = (i) => stdout.subarray(i * one, (i + 1) * one);
    // Around where the parts meet (frames 26, 50 and 75), in the fades, and at both ends.
    const numbers = [0, 1, 4, 12, 24, 25, 26, 27, 40, 48, 49, 50, 51, 53, 56, 63, 66, 70, 73, 74, 75, 76, 80, 84, 86];
    const shown = await page.run(async (edit, numbers, by) => {
      const media = await load('mpeg4.mp4', by);
      const out = [];
      for (const i of numbers) out.push(await base64(pixels(await media.frame(i * 40000, { edit }))));
      await media.close();
      return out;
    }, OWN, numbers, by);
    for (const [i, number] of numbers.entries()) {
      const off = difference(Buffer.from(shown[i], 'base64'), exportedFrame(number));
      assert.ok(off < 6, `frame ${number} differs by ${off}`);
    }
    // The settings change with the very frame.
    const mean = (i, f) => {
      const frame = exportedFrame(i);
      let sum = 0;
      for (let k = 0; k < one; k += 3) sum += f(frame[k], frame[k + 1], frame[k + 2]);
      return sum / (one / 3);
    };
    const colour = (i) => mean(i, (r, g, b) => Math.max(r, g, b) - Math.min(r, g, b));
    const light = (i) => mean(i, (r, g, b) => (r + g + b) / 3);
    assert.ok(colour(25) > 40 && colour(26) < 4 && colour(49) < 4, `${[25, 26, 49].map(colour)}`);
    assert.ok(light(49) > 60 && light(50) < 2 && light(74) < 16 && light(75) > 60, `${[49, 50, 74, 75].map(light)}`);
  });
}

// The first channel of a file at 48 kHz: where the browser has no encoder for sound, FFmpeg's keeps to the rate of the source.
const waveOf = async (path) => {
  const { stdout } = await ffmpeg('-i', path, '-ac', '1', '-ar', '48000', '-f', 'f32le', '-');
  return new Float32Array(stdout.buffer.slice(stdout.byteOffset, stdout.byteOffset + stdout.length));
};

test('the first AAC frame at a video keyframe has the overlap of the preceding frame', async () => {
  const name = 'key-and-sound.mp4';
  // Picture 48 starts at the same instant as AAC frame 75.
  await ffmpeg('-f', 'lavfi', '-i', 'color=s=160x96:r=30:d=2', '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=2',
    '-c:v', 'mpeg4', '-g', '48', '-bf', '0', '-c:a', 'aac', join(dir, name));
  const check = (wave) => {
    const power = (at) => wave.slice(at, at + 240).reduce((sum, v) => sum + v * v, 0);
    const later = power(4800);
    assert.ok(later > 0 && power(0) > 0.8 * later, `power of the first 5 ms ${power(0)}, later ${later}`);
  };
  for (const startUs of [1_600_000, 1_600_001]) {
    const edit = { parts: [{ startUs, endUs: startUs + 300_000 }] };
    const result = await exported(name, 'on-key-' + startUs + '.mp4', edit, { copy: 'never' });
    check(await waveOf(result.path));
    check((await sidesOf(await played(name, edit)))[0]);
  }
});

test('a cut at a fragment boundary does not play the sound of a distant fragment', async () => {
  const name = 'quiet-fragments.mp4';
  // The first fragment is loud, the two at the cut are quiet. With a global index the reader
  // can jump over the middle ones without adding their packets to the sample table.
  // Offset the encoder delay so every group of 48 pictures starts with a new AAC packet.
  await ffmpeg('-f', 'lavfi', '-i', 'color=s=160x96:r=30:d=10', '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=10',
    '-af', 'volume=0.01:enable=gte(t\\,4),asetpts=PTS+1024', '-c:v', 'mpeg4', '-g', '48', '-bf', '0', '-c:a', 'aac',
    '-movflags', '+frag_keyframe+empty_moov+default_base_moof+global_sidx', join(dir, name));
  const check = (wave) => {
    assert.ok(wave.length >= 4800);
    const peak = wave.slice(0, 960).reduce((high, v) => Math.max(high, Math.abs(v)), 0);
    assert.ok(peak > 0.0002 && peak < 0.01, 'expected the quiet tone at the cut, peak ' + peak);
  };
  const edit = { parts: [{ startUs: 6_400_000, endUs: 6_700_000 }] };
  check(await waveOf((await exported(name, 'after-quiet.mp4', edit, { copy: 'never' })).path));
  check((await sidesOf(await played(name, edit)))[0]);
});

test('volumes change where the parts meet, and are not heard to', async () => {
  const parts = [
    { startUs: 0, endUs: S }, { startUs: S, endUs: 2 * S, volume: 0.25 }, { startUs: 2 * S, endUs: 3 * S, volume: 1.5 },
    { startUs: 3 * S, endUs: 4.5 * S, speed: 1.5, volume: 1 }, { startUs: 4.5 * S, endUs: 5.5 * S, volume: 0 },
    { startUs: 7.1234 * S, endUs: 8.1234 * S, fadeInUs: 0.5 * S, fadeOutUs: 0.25 * S }, { startUs: 8.1234 * S, endUs: 9.1234 * S },
  ];
  const [wave] = await sidesOf(await exported('tone.wav', 'volumes.mp4', { volume: 0.5, parts }));
  const loud = (from, to = from + 0.05) => {
    const piece = wave.subarray(Math.round(from * 48000), Math.round(to * 48000));
    return Math.sqrt((2 * piece.reduce((sum, x) => sum + x * x, 0)) / piece.length);
  };
  for (const [at, is] of [
    [0.5, 0.2], [0.94, 0.2], [1.01, 0.1], [1.94, 0.1], [2.01, 0.6], [2.94, 0.6], [3.02, 0.4], [3.93, 0.4], [4.02, 0], [4.9, 0],
    [5.225, 0.1], [5.6, 0.2], [5.85, 0.1], [6.01, 0.2], [6.9, 0.2],
  ]) assert.ok(Math.abs(loud(at) - is) < 0.02, `${loud(at)} loud at ${at} s instead of ${is}`);
  // A click is a bend in the wave; that of the tone itself is 0.00041 at a volume of 1.5.
  let [worst, where] = [0, 0];
  for (let i = 2; i < 6.95 * 48000; i++) {
    const bend = Math.abs(wave[i] - 2 * wave[i - 1] + wave[i - 2]);
    if (bend > worst) [worst, where] = [bend, i / 48000];
  }
  assert.ok(worst < 0.02, `a click of ${worst} at ${where} s`);
});

test('the sound stays in step through many parts of other speeds', async () => {
  const speeds = [1, 1.5, 1, 0.7, 2];
  const parts = Array.from({ length: 38 }, (_, i) => ({ startUs: i * 0.5 * S, endUs: (i + 1) * 0.5 * S, speed: speeds[i % 5], volume: i % 5 === 1 ? 0.5 : 1 }));
  const wave = await waveOf((await exported('beeps.wav', 'steps.mp4', { parts })).path);
  let at = 0;
  for (const [i, { speed }] of parts.entries()) {
    const due = at + 0.25 / speed;
    let found = Math.round(at * 48000 + 480);
    while (Math.abs(wave[found]) < 0.05) found++;
    // What changes the speed may move it by half of its window, but not what follows.
    const [early, late] = speed === 1 ? [-0.002, 0.002] : [-0.04, 0.02];
    const off = found / 48000 - due;
    assert.ok(off > early && off < late, `the beep of part ${i} (speed ${speed}) is off by ${off} s`);
    at += 0.5 / speed;
  }
});

test('turning and flipping an edit takes its parts along', async () => {
  const { turned, flipped } = await import('../src/edit.js');
  const edit = { center: { x: 0.2, y: 0.4 }, parts: [{ startUs: 0, endUs: S, center: { x: 0.25, y: 0.75 }, tilt: 5 }, { startUs: S, endUs: 2 * S, zoom: 2 }] };
  const [part, plain] = flipped(edit).parts;
  assert.deepEqual([part.center, part.tilt, plain], [{ x: 0.75, y: 0.75 }, -5, edit.parts[1]]);
  assert.deepEqual(turned(edit).parts[0].center, { x: 0.25, y: 0.25 });
  assert.deepEqual(flipped(flipped(edit)).parts, edit.parts);
  assert.deepEqual(turned(turned(edit, 1), -1).parts, edit.parts);
});

test('the sound follows the parts and their speed', async () => {
  // The tone of second s is (300 + 100 s) Hz. In the output: 1, 2, then 4 and 5 at double speed, then 0.
  const sound = async (name) => {
    const { stdout } = await ffmpeg('-i', join(dir, name), '-ac', '1', '-ar', '8000', '-f', 's16le', '-');
    return new Int16Array(stdout.buffer.slice(stdout.byteOffset, stdout.byteOffset + (stdout.length & ~1)));
  };
  await exported('mpeg4.mp4', 'pitches.mp4', EDIT);
  const samples = await sound('pitches.mp4');
  const pitch = (samples, from, to) => {
    let crossings = 0;
    for (let i = from * 8000 + 1; i < to * 8000; i++) if (samples[i - 1] < 0 && samples[i] >= 0) crossings++;
    return crossings / (to - from);
  };
  for (const [from, to, hz] of [[0.1, 0.9, 400], [1.1, 1.9, 500], [2.1, 2.4, 700], [2.6, 2.9, 800], [3.2, 4.8, 300]]) {
    const found = pitch(samples, from, to);
    assert.ok(Math.abs(found - hz) < 15, `${from}..${to} s: ${found} Hz instead of ${hz}`);
  }
  // Unless it is to go with the speed.
  const parts = [{ startUs: 2 * S, endUs: 4 * S, speed: 2, keepPitch: false }, { startUs: S, endUs: 1.5 * S, speed: 0.5, keepPitch: false }];
  const r = await exported('mpeg4.mp4', 'pitch.mp4', { parts });
  assert.ok(Math.abs(r.seconds - 2) < 0.06, `${r.seconds} s`);
  const other = await sound('pitch.mp4');
  for (const [from, to, hz] of [[0.1, 0.45, 1000], [0.55, 0.9, 1200], [1.1, 1.9, 200]]) {
    const found = pitch(other, from, to);
    assert.ok(Math.abs(found - hz) < 15, `${from}..${to} s: ${found} Hz instead of ${hz}`);
  }
});

/** When each beep of `wave` begins, in seconds. */
const beepsOf = (wave) => {
  const found = [];
  let last = -Infinity;
  for (let i = 0; i < wave.length; i++) {
    if (Math.abs(wave[i]) < 0.05) continue;
    if (i - last > 4800) found.push(i / 48000);
    last = i;
  }
  return found;
};

test('sound that begins late, has holes or is twice in the file stays with the pictures at another speed', async () => {
  const at = (name) => join(dir, name);
  const film = (name, ...sound) => ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=8', '-t', '8', '-i', at('beeps.wav'), ...sound, '-c:v', 'mpeg4', '-q:v', '5', at(name));
  await Promise.all([
    // Nothing before 1 s, from the beep at 2.75 s to 5 s, for 60 ms at 5.9 s and for a moment at 6.5 s: with samples as they are, where it
    // begins within that beep, and with AAC of which packets are lost.
    film('holes.mkv', '-af', "asetnsamples=480,aselect='gte(t,1)*not(between(t,2.78,5))*not(between(t,5.9,5.955))*not(between(t,6.4,6.6))'", '-c:a', 'pcm_s16le'),
    film('lost.mkv', '-c:a', 'aac', '-bsf:a', 'noise=drop=lt(pts*tb\\,1)+between(pts*tb\\,2.85\\,5)+between(pts*tb\\,5.9\\,5.96)+between(pts*tb\\,6.4\\,6.6)'),
    // The second of these begins 0.3 s before the first one ends.
    ffmpeg('-t', '4', '-i', at('beeps.wav'), '-c:a', 'aac', at('first.ts')),
    ffmpeg('-ss', '3.7', '-t', '4.3', '-i', at('beeps.wav'), '-c:a', 'aac', '-output_ts_offset', '3.7', at('second.ts')),
  ]);
  await writeFile(at('twice.ts'), Buffer.concat([await readFile(at('first.ts')), await readFile(at('second.ts'))]));
  const inHole = (t) => t < 1 || (t > 3 && t < 5);
  /** Compares when the beeps of `wave`, which begins `from` s into the edit, are heard with when those of its parts are seen. */
  const compare = (what, wave, parts, isGone, from = 0, apart = 0) => {
    const due = [];
    let begin = -from;
    for (const { startUs, endUs, speed = 1, keepPitch = true } of parts) {
      for (let t = 0.25; t < endUs / S; t += 0.5) {
        const seen = begin + (t - startUs / S) / speed;
        // What changes the speed alone may move a beep by half of its window, which slow motion makes longer.
        if (t >= startUs / S && !isGone(t) && seen >= 0) due.push({ t, speed, seen, near: apart / speed + (speed === 1 || !keepPitch ? 0.01 : 0.045 / Math.min(speed, 1)) });
      }
      begin += (endUs - startUs) / S / speed;
    }
    const heard = beepsOf(wave);
    assert.equal(heard.length, due.length, `${what}: beeps at ${heard.map((x) => x.toFixed(2))}, not at ${due.map(({ seen }) => seen.toFixed(2))}`);
    due.forEach(({ t, speed, seen, near }, i) => assert.ok(Math.abs(heard[i] - seen) < near, `${what}: ${t} s at ${speed} is heard at ${heard[i]}, not ${seen}`));
  };
  const parts = [
    { startUs: 0, endUs: 8 * S, speed: 2 }, { startUs: 4 * S, endUs: 7 * S, speed: 0.5 }, { startUs: 2.2 * S, endUs: 3.4 * S, speed: 0.3 },
    { startUs: 0, endUs: 8 * S, speed: 2, keepPitch: false }, { startUs: 2.5 * S, endUs: 5.5 * S, speed: 0.7, keepPitch: false }, { startUs: 4 * S, endUs: 7 * S },
  ];
  for (const name of ['holes.mkv', 'lost.mkv']) {
    for (const [how, more] of Object.entries({ alone: {}, 'with a mix': { volume: 1.2 }, 'as one of several': { canvas: { width: 160, height: 90, fps: 25 } } })) {
      compare(`${name} ${how}`, await waveOf((await exported(name, 'in-step.mp4', { ...more, parts })).path), parts, inHole);
    }
    // While it plays, from before the first sound, from within a hole and up to behind the short one.
    for (const [fromUs, part] of [[0.2 * S, { startUs: 0, endUs: 3 * S, speed: 2 }], [S, { startUs: 2.5 * S, endUs: 6.2 * S, speed: 1.5 }], [0.3 * S, { startUs: 5.1 * S, endUs: 6.35 * S }]]) {
      const r = await played(name, { parts: [part] }, { fromUs });
      const bytes = Buffer.from(r.sound, 'base64');
      const samples = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length));
      const wave = new Float32Array(48000 * 3);
      r.pieces.reduce((n, [when, length]) => { // each where it is heard, since playing may leave a hole empty
        wave.set(samples.subarray(n, n + length), Math.round(when * 48000));
        return n + length;
      }, 0);
      compare(`${name} played from ${fromUs / S} s`, wave, [part], inHole, r.at[0] / S);
    }
  }
  // Up to a tenth of a second of what is there twice may stay, as at normal speed.
  for (const speed of [2, 0.5]) {
    const all = [{ startUs: 0, endUs: 7.5 * S, speed }];
    compare(`twice at ${speed}`, await waveOf((await exported('twice.ts', 'once.mp4', { parts: all })).path), all, () => false, 0, 0.1);
  }
});

test('a part has its sound from the cut on where its file says a little later of its first picture', async () => {
  // Matroska has 667 ms for the key picture of 666.67: from there on there is no packet of the sound from before it, and these are 85 ms long. A phone
  // may have taken it 14 ms late.
  for (const late of [0, 0.42]) {
    await ffmpeg('-f', 'lavfi', '-i', `testsrc2=s=160x90:r=30:d=2,settb=1/1000,setpts=round((N+${late}*eq(N\\,20))/0.03)`, '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=2',
      '-fps_mode', 'passthrough', '-enc_time_base', '1/1000', '-c:v', 'mpeg4', '-g', '10', '-c:a', 'flac', '-frame_size', '4096', join(dir, 'behind.mkv'));
    const { path } = await exported('behind.mkv', 'behind-out.mp4', { parts: [{ startUs: 0, endUs: 0.5 * S }, { startUs: 666_667, endUs: 1.5 * S }] }, { copy: 'never' });
    const wave = await waveOf(path);
    const loud = Array.from({ length: 100 }, (_, i) => Math.sqrt(wave.subarray((30 + i) * 480, (31 + i) * 480).reduce((sum, x) => sum + x * x, 0) / 480));
    assert.ok(Math.min(...loud) > 0.7 * Math.max(...loud), `${late} of a frame late, each 10 ms from 0.3 s on: ${loud.map((x) => x.toFixed(3))}`);
  }
});

/** That the tone of `samples`, at 48 kHz, is there without a gap: `[from, to, hz]` for each stretch, in seconds. */
function hasTones(samples, tones, what) {
  for (const [from, to, hz] of tones) {
    for (let at = Math.round(from * 48000); at + 4800 <= Math.round(to * 48000); at += 4800) {
      let [waves, below] = [0, false];
      for (const x of samples.subarray(at, at + 4800)) {
        if (x < -0.05) below = true;
        else if (x > 0.05 && below) [waves, below] = [waves + 1, false];
      }
      assert.ok(Math.abs(waves * 10 - hz) <= 30, `${what}: ${waves * 10} Hz at ${at / 48000} s instead of ${hz}`);
    }
  }
}

test('no sound is missing behind a cut where a file has it ahead of its pictures', async () => {
  // Much of WMV is like this, and what was sent live: here by 1.5 s. FFmpeg seeks by the pictures, so it comes out behind all that.
  const at = (name) => join(dir, name);
  const ahead = ['-audio_preload', '1500000', '-max_interleave_delta', '0'];
  const films = {
    'ahead.mkv': ['-c:v', 'mpeg4', '-c:a', 'aac'],
    'ahead.ts': ['-c:v', 'mpeg2video', '-c:a', 'mp2'],
    'ahead.flv': ['-c:v', 'flv', '-c:a', 'aac'],
    'ahead.wmv': ['-c:v', 'wmv2', '-c:a', 'wmav2', '-b:a', '128k', '-packet_size', '769'], // one of sound in each, else FFmpeg stops
  };
  await browserFile();
  await Promise.all([
    ...Object.entries(films).map(([name, codecs]) => ffmpeg(...SOURCE, ...codecs, '-q:v', '2', '-g', '25', ...ahead, at(name))),
    ffmpeg('-i', at('h264.mp4'), '-c', 'copy', ...ahead, at('ahead-h264.mkv')),
  ]);
  // The tone of second s is (300 + 100 s) Hz, and none of the parts begins with a key picture.
  const parts = [{ startUs: 3.32 * S, endUs: 4.02 * S }, { startUs: 1.2 * S, endUs: 2 * S }, { startUs: 4.6 * S, endUs: 5 * S }];
  const tones = [[0, 0.6, 600], [0.7, 1.5, 400], [1.5, 1.9, 700]];
  for (const name of [...Object.keys(films), 'ahead-h264.mkv']) {
    const made = await exported(name, `from-${name}.mp4`, { parts });
    assert.equal(made.decodedBy, name === 'ahead-h264.mkv' ? 'browser' : 'ffmpeg', name);
    assert.ok(Math.abs(made.seconds - 1.9) < 0.06, `${name}: ${made.seconds} s`);
    hasTones(await waveOf(made.path), tones, `${name}, exported`);
    const { how, sound } = await played(name, { parts }, { fromUs: 0.2 * S });
    assert.equal(how, 'ended', name); // a busy machine may have to wait on the way, which is no gap in the sound
    const bytes = Buffer.from(sound, 'base64');
    const samples = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length));
    hasTones(samples, [[0, 0.4, 600], [0.5, 1.3, 400], [1.3, 1.7, 700]], `${name}, played from inside a part`);
  }
});

// The sound of a playback, each piece where it is heard: what was too late or never came is silent.
const heardOf = (r) => {
  const bytes = Buffer.from(r.sound, 'base64');
  const samples = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length));
  const wave = new Float32Array(Math.round((r.pieces.at(-1)[0] + 1) * 48000) + r.pieces.at(-1)[1]);
  r.pieces.reduce((n, [when, length]) => (wave.set(samples.subarray(n, n + length), Math.round(when * 48000)), n + length), 0);
  return wave;
};

/** Where in `wave` a sound that is 0.4 loud begins and ends, in seconds: by turns, to a hundredth. */
const edgesOf = (wave) => {
  const found = [];
  for (let i = 0; i + 480 <= wave.length; i += 480) {
    const isLoud = Math.sqrt(wave.subarray(i, i + 480).reduce((sum, x) => sum + x * x, 0) / 480) > 0.14;
    if (isLoud !== (found.length % 2 === 1)) found.push(i / 48000);
  }
  if (found.length % 2 === 1) found.push(wave.length / 48000);
  return found;
};

test('what plays is heard as far as the export of it, whatever the file lacks of its sound', async () => {
  const at = (name) => join(dir, name);
  // None from 1 to 1.5 s and from 3 to 4.6 s; and none before 3.6 s, which is later than anything is waited for.
  const film = (name, gone, more = []) => ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=6', '-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*t*440):s=48000:d=6', ...more, '-af', `asetnsamples=480,aselect=not(${gone})`, '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'pcm_s16le', at(name));
  await Promise.all([film('two-holes.mkv', 'between(t\\,0.995\\,1.495)+between(t\\,2.995\\,4.595)'), film('late.mkv', 'lt(t\\,3.595)')]);
  const part = (from, until, more = {}) => ({ startUs: from * S, endUs: until * S, ...more });
  for (const [what, name, edit] of [
    ['a hole at a quarter of the speed', 'two-holes.mkv', { parts: [part(0.8, 1.6, { speed: 0.25 })] }],
    ['a long hole', 'two-holes.mkv', { parts: [part(2.7, 4.9)] }],
    ['a long hole, with a mix', 'two-holes.mkv', { volume: 1.2, parts: [part(2.7, 4.9)] }],
    ['a cut in a hole', 'two-holes.mkv', { parts: [part(2.8, 3.7), part(3.7, 4.8)] }],
    ['a part that ends in a hole', 'two-holes.mkv', { parts: [part(2.8, 3.5), part(0.3, 0.8)] }],
    ['sound that begins late', 'late.mkv', { parts: [part(0.2, 4, { speed: 2 })] }],
    ['sound that ends early', 'short-sound.mp4', { volume: 3.2, parts: [part(0.5, 2.5), part(0.2, 0.6)] }],
    ['a film without sound among others', ['two-holes.mkv', 'silent.mp4'], { canvas: { width: 320, height: 180, fps: 25 }, parts: [part(0.2, 0.6, { file: 1 }), part(0, 0.8, { file: 2 }), part(0.2, 0.6, { file: 1 })] }],
  ]) {
    const file = await (Array.isArray(name) ? exportedReel(name, 'heard.mp4', edit, { copy: 'never' }) : exported(name, 'heard.mp4', edit));
    const wanted = edgesOf(await waveOf(file.path));
    const r = await played(name, edit);
    const found = edgesOf(heardOf(r));
    if (process.env.LOOK) console.log(`${what}: ${found}; in the file ${wanted}; ${r.states}, ${r.gaps} gaps, late: ${r.late}`);
    assert.ok(wanted.length >= 2 && found.length === wanted.length && found.every((s, i) => Math.abs(s - wanted[i]) < 0.035), `${what}: heard between ${found}, not ${wanted}`);
    assert.deepEqual([r.how, r.gaps, r.late, r.states], ['ended', 0, false, ['playing', 'ended']], what);
  }
});

// Frames of the page as RGBA, one for each edit.
const frames = (name, edits, atUs = 0) => page.run(async (name, edits, atUs) => {
  const media = await load(name);
  const out = [];
  for (const edit of edits) {
    const bitmap = await media.frame(atUs, { edit });
    out.push({ size: [bitmap.width, bitmap.height], data: await base64(pixels(bitmap)) });
  }
  await media.close();
  return out;
}, name, edits, atUs).then((all) => all.map(({ size, data }) => ({ size, data: Buffer.from(data, 'base64') })));

test('shape, zoom, tilt, flip and turns show the right part of the picture', async () => {
  const { turned, flipped } = await import('../src/edit.js');
  const corner = { aspect: 1, zoom: 2, center: { x: 0.25, y: 0.75 } };
  const [cos, sin] = [Math.cos(Math.PI / 18), Math.sin(Math.PI / 18)];
  const grown = 1 / (0.995 * Math.min(640 / (640 * cos + 360 * sin), 360 / (640 * sin + 360 * cos)));
  const tilt = `scale=${Math.round(320 * grown) * 2}:${Math.round(180 * grown) * 2}:flags=bicubic,rotate=PI/18:ow=640:oh=360`;
  const cases = [
    [corner, [360, 360], 'crop=180:180:70:180,scale=360:360:flags=bicubic'],
    [flipped(corner), [360, 360], 'crop=180:180:70:180,hflip,scale=360:360:flags=bicubic'],
    [turned(corner), [360, 360], 'crop=180:180:70:180,transpose=clock,scale=360:360:flags=bicubic'],
    [turned(flipped(corner), -1), [360, 360], 'crop=180:180:70:180,hflip,transpose=cclock,scale=360:360:flags=bicubic'],
    [{ tilt: 10 }, [640, 360], tilt],
    [flipped({ tilt: 10 }), [640, 360], `${tilt},hflip`],
    [{ aspect: 9 / 16 }, [202, 360], 'crop=202:360,scale=202:360'],
  ];
  const found = await frames('mpeg4.mp4', cases.map(([edit]) => edit));
  await Promise.all(cases.map(async ([edit, size, filters], i) => {
    assert.deepEqual(found[i].size, size, JSON.stringify(edit));
    const { stdout } = await ffmpeg('-i', join(dir, 'mpeg4.mp4'), '-vf', `${filters},format=rgb24`, '-frames:v', '1', '-f', 'rawvideo', '-');
    const off = difference(found[i].data, stdout);
    assert.ok(off < 8, `${JSON.stringify(edit)}: the pictures differ by ${off}`);
  }));
  // However it is tilted, nothing from beyond the edges comes in.
  const white = [];
  for (const tilt of [-45, -20, 3, 45]) for (const aspect of [null, 9 / 16, 1, 3]) white.push({ tilt, aspect, center: { x: tilt < 0 ? 0 : 1, y: 1 } });
  for (const [i, { data }] of (await frames('white.mp4', white)).entries()) {
    assert.ok(data.every((v) => v > 245), JSON.stringify(white[i]));
  }
});

test('the looks', async () => {
  const names = ['none', 'film', 'warm', 'cool', 'fade', 'mono'];
  const edits = [...names.map((look) => ({ look })), { look: 'mono', brightness: 0.4 }];
  const mean = ({ data }) => {
    const sum = [0, 0, 0];
    let colour = 0;
    let darkest = 255;
    for (let i = 0; i < data.length; i += 4) {
      const [r, g, b] = [data[i], data[i + 1], data[i + 2]];
      sum[0] += r;
      sum[1] += g;
      sum[2] += b;
      colour += Math.max(r, g, b) - Math.min(r, g, b);
      darkest = Math.min(darkest, (r + g + b) / 3);
    }
    const n = data.length / 4;
    return { light: (sum[0] + sum[1] + sum[2]) / 3 / n, warmth: (sum[0] - sum[2]) / n, colour: colour / n, darkest };
  };
  const [none, film, warm, cool, fade, mono, bright] = (await frames('pale.mp4', edits)).map(mean);
  assert.ok(warm.warmth > none.warmth + 10 && cool.warmth < none.warmth - 10, JSON.stringify([none, warm, cool]));
  assert.ok(film.colour < none.colour && fade.colour < film.colour);
  assert.ok(fade.darkest > none.darkest + 15);
  assert.ok(mono.colour < 1 && bright.colour < 1 && bright.light > mono.light + 15);
});

test('H.264 and AAC in, a smaller size out', async () => {
  for (const by of ['browser', 'ffmpeg']) {
    const whole = by === 'browser' ? await browserFile() : null;
    if (whole) assert.deepEqual([whole.video.codec_name, whole.audio.codec_name, whole.video.nb_read_frames], ['h264', 'aac', '150']);
    const r = await exported('h264.mp4', `small-${by}.mp4`, { parts: [{ startUs: 2 * S, endUs: 5 * S }], contrast: 1.2 }, { shortSide: 180 }, by);
    assert.deepEqual([r.decodedBy, r.video.width, r.video.height, r.video.nb_read_frames], [by, 320, 180, '75']);
    assert.ok(Math.abs(r.seconds - 3) < 0.06);
  }
});

test('formats the browser cannot decode, files without sound or picture', async () => {
  const mkv = await exported('lossless.mkv', 'from-mkv.mp4', {});
  assert.deepEqual([mkv.decodedBy, mkv.encodedBy, mkv.video.nb_read_frames, mkv.audio.codec_name], ['ffmpeg', 'browser', '150', 'aac']);
  const silent = await exported('silent.mp4', 'from-silent.mp4', {});
  assert.deepEqual([silent.video.nb_read_frames, silent.audio], ['50', undefined]);
  const sound = await exported('sound.m4a', 'from-sound.mp4', { parts: [{ startUs: S, endUs: 2 * S }] });
  assert.equal(sound.video, undefined);
  assert.ok(Math.abs(sound.seconds - 1) < 0.06);
});

test('the export goes to memory and to a file alike', async () => {
  const memory = await exported('mpeg4.mp4', 'memory.mp4', { parts: [{ startUs: 0, endUs: S }] }, { sink: 'memory' });
  assert.equal(memory.storedIn, 'memory');
  const written = await page.run(async () => {
    const root = await navigator.storage.getDirectory();
    const handle = await root.getFileHandle('chosen.mp4', { create: true });
    const media = await load('mpeg4.mp4');
    const done = await media.export({ parts: [{ startUs: 0, endUs: 1e6 }] }, { handle });
    const { size } = await handle.getFile();
    await root.removeEntry('chosen.mp4');
    return { storedIn: done.storedIn, bytes: done.bytes, size };
  });
  assert.equal(written.storedIn, 'disk');
  assert.equal(written.size, written.bytes);
});

test('cancelling ends the work and leaves nothing behind', async () => {
  const near = { fromUs: 0, x: 0.3, y: 0.2, width: 0.4 };
  for (const by of ['browser', 'ffmpeg']) for (const isNear of [false, true]) {
    const zoomed = (untilUs) => (isNear ? { zooms: [{ ...near, untilUs, easeUs: untilUs / 3 }] } : {});
    const r = await page.run(async (by, longZoom, shortZoom) => {
      const media = await load('mpeg4.mp4', by);
      const short = async () => {
        const { file, bytes } = await media.export({ parts: [{ startUs: 0, endUs: 1e6 }], ...shortZoom });
        return { bytes, sum: [...new Uint32Array(await crypto.subtle.digest('SHA-256', await file.arrayBuffer()))].join() };
      };
      const first = await short();
      const abort = new AbortController();
      const long = { parts: Array.from({ length: 200 }, () => ({ startUs: 0, endUs: 6e6 })), ...longZoom };
      const files = async () => {
        const names = await storedNames();
        return names;
      };
      const before = await files(); // the other engine's last export stays
      let at = 0;
      let after = 0;
      const reason = await media.export(long, {
        signal: abort.signal,
        onProgress: () => {
          if (at !== 0) after++;
          else {
            at = performance.now();
            abort.abort();
          }
        },
      }).then(() => 'finished', (error) => error.reason);
      const ms = performance.now() - at;
      const left = (await files()).filter((name) => !before.includes(name));
      const again = await short(); // the worker is still good
      return { reason, ms, after, left, again: again.bytes > 0, same: again.sum === first.sum };
    }, by, zoomed(1200 * S), zoomed(S));
    assert.equal(r.reason, 'cancelled');
    assert.ok(r.ms < 2000, `${r.ms} ms`);
    assert.ok(r.after <= 1);
    assert.deepEqual([r.left, r.again], [[], true]);
    if (by === 'ffmpeg') assert.ok(r.same); // of what was cancelled nothing is in it
  }
});

for (const by of ['browser', 'ffmpeg']) {
  test(`a colour or a fade that changes takes neither reading nor decoding, by ${by}`, async () => {
    const r = await page.run(async (prefer) => {
      const blob = await bytes('order.mp4');
      const sum = (a, b) => a.reduce((most, x, i) => Math.max(most, Math.abs(x - b[i])), 0);
      const seen = async (media, us, edit) => {
        const bitmap = await media.frame(us, { edit });
        return new Uint8Array(await pixels(bitmap).arrayBuffer());
      };
      const engine = faulty(prefer);
      const media = await engine.open(blob);
      const edits = [{}, { brightness: 0.3 }, { look: 'warm', warmth: 0.4 }, { fadeInUs: 2e6 }, { fadeOutUs: 2e6, contrast: 1.4 }, {}];
      await seen(media, 1e6, edits[0]);
      const before = await engine.counts('screen');
      const again = [];
      for (const edit of edits) again.push(await seen(media, 1e6, edit));
      const after = await engine.counts('screen');
      // Each of them alone, by an engine that has kept nothing.
      const off = [];
      for (const [i, edit] of edits.entries()) {
        const fresh = faulty(prefer);
        off.push(sum(again[i], await seen(await fresh.open(blob), 1e6, edit)));
        fresh.close();
      }
      const moved = [await seen(media, 1.5e6, edits[1]), await seen(media, 1e6, { ...edits[1], zoom: 2 })];
      const more = await engine.counts('screen');
      engine.close();
      return { off, changed: again.slice(1, 5).map((x) => sum(x, again[0])), moved: moved.map((x) => sum(x, again[1])),
        decoded: [after.decoded - before.decoded, more.decoded - after.decoded] };
    }, by === 'ffmpeg' ? { decode: 'ffmpeg' } : {});
    assert.deepEqual(r.off, [0, 0, 0, 0, 0, 0]);
    assert.ok(r.changed.every((x) => x > 5), `${r.changed}`);
    assert.ok(r.moved[0] > 5, `${r.moved}`);
    assert.equal(r.decoded[0], 0);
    if (by === 'browser') assert.ok(r.decoded[1] > 0);
  });
}

test('thumbnails, peaks, plan, and a frame that is overtaken', async () => {
  const r = await page.run(async () => {
    const media = await load('mpeg4.mp4');
    const strip = [];
    const [first, second, peaks, plan] = await Promise.all([
      media.frame(1e6), media.frame(2e6), load('lossless.mkv').then((m) => m.peaks(12)), media.plan({}, { shortSide: 180 }),
      media.thumbnails([5e6, 0, 6e6], ({ index, bitmap }) => strip.push([index, bitmap.width, bitmap.height]), { maxHeight: 90 }),
    ]);
    const silent = await (await load('silent.mp4')).plan({});
    return { first, second: second.width, peaks: [...peaks], plan, strip, silent: silent.bytes, info: [media.durationUs, media.video, media.audio] };
  });
  assert.deepEqual([r.first, r.second], [null, 640]);
  assert.deepEqual(r.strip, [[0, 160, 90], [1, 160, 90], [2, 160, 90]]);
  assert.ok(r.peaks.every((p) => p > 0.38 && p < 0.42), `${r.peaks}`);
  assert.deepEqual([r.plan.width, r.plan.height, r.plan.lengthUs, r.plan.encodedBy], [320, 180, r.info[0], 'browser']);
  assert.ok(r.plan.bytes > 0 && r.plan.roomBytes > r.plan.bytes && r.silent > 0);
  assert.deepEqual(r.info[1], { width: 640, height: 360, fps: 25, codec: 'mpeg4', bitRate: r.info[1].bitRate, decodable: true });
  assert.deepEqual(r.info[2], { codec: 'aac', sampleRate: 44100, channels: 1, decodable: true });
});

// Plays in the page a file, or several by their numbers; gives the pictures' times and the sound as the context got it.
const played = (name, edit, options = {}, by = 'browser') => page.run(async (name, edit, options, by) => {
  const files = await Promise.all([name].flat().map((one) => load(one, by)));
  const media = Array.isArray(name) ? engines[by].join(Object.fromEntries(files.map((file, i) => [i + 1, file]))) : files[0];
  if (options.claim) media.info.streams[media.info.video].codec = options.claim;
  const sounds = options.sounds && (await opened(options.sounds, by));
  const pieces = [];
  const { start } = AudioBufferSourceNode.prototype;
  AudioBufferSourceNode.prototype.start = function (when, offset) {
    const again = pieces.findIndex(({ buffer }) => buffer === this.buffer);
    if (again >= 0) pieces.length = again; // from here on the sound was still to come when the playing had to wait
    pieces.push({ when: when - offset, late: offset > 1e-4, buffer: this.buffer }); // less is only rounded
    return start.call(this, when, offset);
  };
  try {
    const at = [];
    const states = [];
    let shown = null;
    const playback = media.play(edit, {
      ...options, sounds, onState: (state) => states.push(state),
      onPicture: (picture, us) => {
        at.push(us);
        if (at.length !== 5) return picture.close();
        const c = new OffscreenCanvas(picture.displayWidth ?? picture.width, picture.displayHeight ?? picture.height).getContext('2d');
        c.drawImage(picture, 0, 0);
        shown = { us, pixels: new Blob([c.getImageData(0, 0, c.canvas.width, c.canvas.height).data]) };
        picture.close();
      },
    });
    const started = performance.now();
    const how = await playback.done;
    const ms = performance.now() - started;
    const same = shown && (await media.frame(shown.us, { edit, ...options }));
    await media.close();
    if (Array.isArray(name)) await Promise.all(files.map((file) => file.close()));
    const length = pieces.reduce((sum, { buffer }) => sum + buffer.length, 0);
    const [sound, right] = [new Float32Array(length), new Float32Array(length)];
    let gaps = 0;
    pieces.reduce((n, { when, buffer }, i) => {
      sound.set(buffer.getChannelData(0), n);
      right.set(buffer.getChannelData(buffer.numberOfChannels - 1), n);
      if (i > 0 && Math.abs(when - pieces[i - 1].when - pieces[i - 1].buffer.duration) > 1e-6) gaps++;
      return n + buffer.length;
    }, 0);
    return {
      how, ms, at, states, gaps, late: pieces.some((p) => p.late), pieces: pieces.map((p) => [p.when - pieces[0].when, p.buffer.length]), positionUs: playback.positionUs, sound: await base64(new Blob([sound])), right: await base64(new Blob([right])),
      picture: shown && [await base64(shown.pixels), await base64(pixels(same))],
    };
  } finally {
    AudioBufferSourceNode.prototype.start = start;
  }
}, name, edit, options, by);

for (const by of ['browser', 'ffmpeg']) {
  test(`playing gives the pictures and the sound of the edit, by ${by}`, async () => {
    const edit = { parts: [{ startUs: S, endUs: 2 * S }, { startUs: 4 * S, endUs: 6 * S, speed: 2 }], rotate: 1, brightness: 0.2, volume: 0.5, fadeInUs: S };
    const r = await played('mpeg4.mp4', edit, { fromUs: 0.5 * S, maxHeight: 320 }, by);
    assert.deepEqual([r.how, r.positionUs, r.states.at(-1), r.gaps], ['ended', 2 * S, 'ended', 0]);
    // 25 a second, some of which a busy machine does not get to show.
    assert.ok(r.at.every((us, i) => us % 40000 === 0 && us >= 0.48 * S && us < 2 * S && (i === 0 || us > r.at[i - 1])), `${r.at}`);
    assert.equal(r.at[0], 0.48 * S); // the frame on screen at 0.5 s
    const [shown, still] = r.picture.map((p) => Buffer.from(p, 'base64'));
    assert.ok(difference(shown, still, 4, 4) < 3);
    const bytes = Buffer.from(r.sound, 'base64');
    const samples = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length));
    assert.ok(Math.abs(samples.length / 48000 - 1.52) < 0.01, `${samples.length}`);
    const tone = (from, to) => {
      const piece = samples.subarray(from * 48000, to * 48000);
      let crossings = 0;
      for (let i = 1; i < piece.length; i++) if (piece[i - 1] < 0 && piece[i] >= 0) crossings++;
      return [crossings / (to - from), Math.sqrt((2 * piece.reduce((sum, x) => sum + x * x, 0)) / piece.length)];
    };
    // From 0.48 s: second 1 of the file, then 4 and 5 at double speed. The fade still goes on at first.
    for (const [from, to, hz, loud] of [[0, 0.1, 400, 0.115], [0.6, 0.95, 700, 0.2], [1.1, 1.45, 800, 0.2]]) {
      const [found, amplitude] = tone(from, to);
      assert.ok(Math.abs(found - hz) < 20, `${from}..${to} s: ${found} Hz instead of ${hz}`);
      assert.ok(Math.abs(amplitude - loud) < 0.02, `${from}..${to} s: ${amplitude} loud instead of ${loud}`);
    }
  });
}

test('playing from inside a part with settings of its own', async () => {
  const edit = {
    volume: 0.5, parts: [{ startUs: 0, endUs: S }, { startUs: S, endUs: 2.5 * S, look: 'mono', zoom: 2, volume: 1, fadeInUs: S, fadeOutUs: 0.25 * S }],
  };
  const r = await played('mpeg4.mp4', edit, { fromUs: 1.4 * S, maxHeight: 320 });
  assert.deepEqual([r.how, r.at[0], r.gaps], ['ended', 1.4 * S, 0]);
  const [shown, still] = r.picture.map((p) => Buffer.from(p, 'base64'));
  assert.ok(difference(shown, still, 4, 4) < 3);
  const bytes = Buffer.from(r.sound, 'base64');
  const samples = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length));
  assert.ok(Math.abs(samples.length / 48000 - 1.1) < 0.01, `${samples.length}`);
  for (const [from, is] of [[0.075, 0.2], [0.275, 0.28], [0.7, 0.4], [0.95, 0.2]]) {
    const piece = samples.subarray(from * 48000, (from + 0.05) * 48000);
    const loud = Math.sqrt((2 * piece.reduce((sum, x) => sum + x * x, 0)) / piece.length);
    assert.ok(Math.abs(loud - is) < 0.025, `${loud} loud at ${from} s instead of ${is}`);
  }
});

test('playing files whose sound is missing, alone or shorter than the picture', async () => {
  const quick = { parts: [{ startUs: 0, endUs: 6 * S, speed: 4 }] };
  const short = await played('short-sound.mp4', quick);
  assert.deepEqual([short.how, short.at.at(-1) > 1.2 * S], ['ended', true]);
  const silent = await played('silent.mp4', { parts: [{ startUs: S, endUs: 2 * S }] });
  assert.deepEqual([silent.how, silent.sound, silent.at[0]], ['ended', '', 0]);
  // A stream that the browser says it decodes and then cannot: FFmpeg goes on.
  const wrong = await played('silent.mp4', { parts: [{ startUs: S, endUs: 2 * S }] }, { claim: 'vp8' });
  assert.deepEqual([wrong.how, wrong.at[0], wrong.at.length > 5], ['ended', 0, true]);
  const alone = await played('sound.m4a', { parts: [{ startUs: 0, endUs: S }] });
  assert.deepEqual([alone.how, alone.at], ['ended', []]);
  assert.equal(Buffer.from(alone.sound, 'base64').length, 48000 * 4);
});

test('a playback is paused, goes on, and ends when stopped or when another one starts', async () => {
  const r = await page.run(async () => {
    const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
    const media = await load('mpeg4.mp4');
    let pictures = 0;
    const is = (playback, state) => new Promise((resolve) => (playback.onState = (s) => s === state && resolve()));
    const first = media.play({}, {
      onPicture: (picture) => {
        picture.close();
        pictures++;
      },
    });
    await is(first, 'playing');
    await wait(300);
    first.pause();
    await wait(100); // the context takes a moment to stand still
    const [at, count] = [first.positionUs, pictures];
    await wait(300);
    const stood = [first.positionUs - at, pictures - count];
    first.resume();
    await is(first, 'playing');
    await wait(300);
    const moved = first.positionUs - at;
    const second = media.play({}, { fromUs: 5e6 });
    const ends = [await first.done];
    await is(second, 'playing');
    second.stop();
    const stopped = second.positionUs;
    ends.push(await second.done);
    const why = [];
    try {
      media.play({ parts: [] });
    } catch (error) {
      why.push(error.reason);
    }
    return { at, stood, moved, ends, stopped, why };
  });
  assert.ok(r.at > 0.2 * S && r.at < 3 * S, `${r.at}`);
  assert.deepEqual(r.stood, [0, 0]);
  assert.ok(r.moved > 0.2 * S);
  assert.ok(r.stopped >= 5 * S);
  assert.deepEqual([r.ends, r.why], [['stopped', 'stopped'], ['bad-edit']]);
});

test('playback renders pop-free fades on start, pause, resume, seek, switch and stop in real audio samples without shifting A/V sync', async () => {
  // 100 Hz sine wave (~0.875 peak): natural adjacent-sample step <= 0.012; an unfaded cut steps ~0.85.
  await ffmpeg('-f', 'lavfi', '-i', 'color=c=blue:s=160x120:r=25:d=6', '-f', 'lavfi', '-i', 'sine=frequency=100:sample_rate=48000:duration=6', '-af', 'volume=7.0', '-c:v', 'mpeg4', '-c:a', 'aac', '-b:a', '128k', '-shortest', join(dir, 'tone-100hz.mp4'));
  const r = await page.run(async () => {
    const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
    const media = await load('tone-100hz.mp4');
    const is = (playback, state) => new Promise((resolve) => (playback.onState = (s) => s === state && resolve()));
    const { connect } = AudioNode.prototype;
    const { start: origStart } = AudioBufferSourceNode.prototype;
    // Install an AudioWorklet tap on the audio rendering thread so main-thread stalls never drop samples.
    const workletUrl = URL.createObjectURL(new Blob([
      'class Tap extends AudioWorkletProcessor { process(inputs) { const ch = inputs[0]?.[0]; if (ch) this.port.postMessage(ch.slice()); return true; } } registerProcessor("tap", Tap);',
    ], { type: 'application/javascript' }));
    const ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'playback' });
    await ctx.audioWorklet.addModule(workletUrl);
    URL.revokeObjectURL(workletUrl);
    const tap = new AudioWorkletNode(ctx, 'tap', { numberOfInputs: 1, numberOfOutputs: 1, channelCount: 1, channelCountMode: 'explicit' });
    let recorded = [];
    tap.port.onmessage = ({ data }) => recorded.push(data);
    tap.connect(ctx.destination);
    const oldSound = engine.sound;
    engine.sound = ctx;
    const sampleCount = () => recorded.reduce((n, b) => n + b.length, 0);
    const maxStep = (fromSample, toSample) => {
      const flat = new Float32Array(sampleCount());
      let off = 0;
      for (const b of recorded) {
        flat.set(b, off);
        off += b.length;
      }
      const lo = Math.max(1, fromSample);
      const hi = Math.min(flat.length, toSample);
      let max = 0;
      let peak = 0;
      for (let i = lo; i < hi; i++) {
        const d = Math.abs(flat[i] - flat[i - 1]);
        if (d > max) max = d;
        const a = Math.abs(flat[i]);
        if (a > peak) peak = a;
      }
      return { max: +max.toFixed(4), peak: +peak.toFixed(4), samples: hi - lo };
    };
    const starts = [];
    AudioNode.prototype.connect = function (to, ...more) {
      if (to === ctx.destination && this !== tap && this instanceof GainNode) connect.call(this, tap);
      return connect.call(this, to, ...more);
    };
    AudioBufferSourceNode.prototype.start = function (when, offset) {
      starts.push({ when, offset });
      return origStart.call(this, when, offset);
    };
    try {
      const m = {};
      // 1. Start
      recorded = [];
      const first = media.play({}, { onPicture: (p) => p.close() });
      await is(first, 'playing');
      await wait(350);
      m.start = maxStep(0, sampleCount());
      // 2. Pause + positionUs drift check
      const beforePause = sampleCount();
      first.pause();
      const pos0 = first.positionUs;
      await wait(100);
      const pos100 = first.positionUs;
      await wait(250);
      m.pause = maxStep(Math.max(0, beforePause - 2048), sampleCount());
      m.pauseDriftUs = Math.abs(pos100 - pos0);
      m.pausedState = first.context.state;
      // 3. Resume
      const beforeResume = sampleCount();
      first.resume();
      await is(first, 'playing');
      await wait(250);
      m.resume = maxStep(Math.max(0, beforeResume - 1024), sampleCount());
      // 4. Seek (fromUs = 2 s) + A/V sync check
      starts.length = 0;
      const seekPics = [];
      const beforeSeek = sampleCount();
      const second = media.play({}, { fromUs: 2e6, onPicture: (p, us) => (seekPics.push(us), p.close()) });
      await is(second, 'playing');
      await wait(250);
      m.seek = maxStep(Math.max(0, beforeSeek - 2048), sampleCount());
      m.seekFirstPicUs = seekPics[0];
      m.seekAvShift = starts[0] ? starts[0].when - second.origin : null;
      m.secondCtxState = second.context.state;
      // 5. Switch edit (e.g. toggling audio setting)
      const beforeSwitch = sampleCount();
      const third = media.play({ volume: 0.7 }, { fromUs: 2.5e6, onPicture: (p) => p.close() });
      await is(third, 'playing');
      await wait(250);
      m.switch = maxStep(Math.max(0, beforeSwitch - 2048), sampleCount());
      // 6. Stop
      const beforeStop = sampleCount();
      third.stop();
      await third.done;
      await wait(350);
      m.stop = maxStep(Math.max(0, beforeStop - 2048), sampleCount());
      m.stoppedState = third.context.state;
      return m;
    } finally {
      AudioNode.prototype.connect = connect;
      AudioBufferSourceNode.prototype.start = origStart;
      tap.disconnect();
      engine.sound = oldSound;
      await ctx.close();
      await media.close();
    }
  });
  for (const name of ['start', 'pause', 'resume', 'seek', 'switch', 'stop']) {
    assert.ok(r[name].peak > 0.3, `${name} had no audio (peak=${r[name].peak})`);
    assert.ok(r[name].max <= 0.04, `${name} popped: max adjacent sample diff ${r[name].max}`);
  }
  assert.equal(r.pauseDriftUs, 0, `pause positionUs drifted by ${r.pauseDriftUs} us`);
  assert.equal(r.pausedState, 'suspended');
  assert.equal(r.secondCtxState, 'running');
  assert.equal(r.stoppedState, 'suspended');
  assert.equal(r.seekFirstPicUs, 2e6);
  assert.ok(Math.abs(r.seekAvShift) < 1e-6, `seekAvShift=${r.seekAvShift}`);
});

test('resuming after a 300 ms main-thread stall during pause does not skip ahead', async () => {
  const r = await page.run(async () => {
    const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
    const media = await load('mpeg4.mp4');
    const is = (playback, state) => new Promise((resolve) => (playback.onState = (s) => s === state && resolve()));
    const workletUrl = URL.createObjectURL(new Blob([
      'class Tap extends AudioWorkletProcessor { process(inputs) { const ch = inputs[0]?.[0]; if (ch) this.port.postMessage(ch.slice()); return true; } } registerProcessor("tap-stall", Tap);',
    ], { type: 'application/javascript' }));
    const ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'playback' });
    await ctx.audioWorklet.addModule(workletUrl);
    URL.revokeObjectURL(workletUrl);
    const tap = new AudioWorkletNode(ctx, 'tap-stall', { numberOfInputs: 1, numberOfOutputs: 1, channelCount: 1, channelCountMode: 'explicit' });
    const recorded = [];
    tap.port.onmessage = ({ data }) => recorded.push(data);
    tap.connect(ctx.destination);
    const { connect } = AudioNode.prototype;
    AudioNode.prototype.connect = function (to, ...more) {
      if (to === ctx.destination && this !== tap && this instanceof GainNode) connect.call(this, tap);
      return connect.call(this, to, ...more);
    };
    const oldSound = engine.sound;
    engine.sound = ctx;
    try {
      const pb = media.play({}, { onPicture: (p) => p.close() });
      await is(pb, 'playing');
      await wait(450);
      pb.pause();
      const atPause = pb.positionUs;
      // Synchronously stall the main thread for 300 ms right after pause().
      const t0 = performance.now();
      while (performance.now() - t0 < 300) { /* busy */ }
      pb.resume();
      const atResume = pb.positionUs;
      await is(pb, 'playing');
      await wait(0); // drain worklet silence messages queued during the synchronous stall
      const beforePlaying = recorded.reduce((n, b) => n + b.length, 0);
      await wait(250);
      const afterCount = recorded.reduce((n, b) => n + b.length, 0);
      const flat = new Float32Array(afterCount - beforePlaying);
      let off = 0;
      let seen = 0;
      for (const b of recorded) {
        if (seen + b.length > beforePlaying) {
          const slice = b.subarray(Math.max(0, beforePlaying - seen));
          flat.set(slice, off);
          off += slice.length;
        }
        seen += b.length;
      }
      // Measure tone frequency in the resumed audio (mpeg4.mp4 has 300 Hz in 0..1 s, 400 Hz in 1..2 s).
      const probe = flat.subarray(Math.max(0, flat.length - 8400), Math.max(0, flat.length - 1200));
      let crossings = 0;
      for (let i = 1; i < probe.length; i++) if (probe[i - 1] < 0 && probe[i] >= 0) crossings++;
      const hz = probe.length > 0 ? (crossings * 48000) / probe.length : 0;
      pb.stop();
      await pb.done;
      return { atPause, atResume, jumpUs: atResume - atPause, hz: Math.round(hz) };
    } finally {
      AudioNode.prototype.connect = connect;
      tap.disconnect();
      engine.sound = oldSound;
      await ctx.close();
      await media.close();
    }
  });
  assert.ok(Math.abs(r.jumpUs) <= 30_000, `resume jumped by ${Math.round(r.jumpUs / 1000)} ms (atPause=${r.atPause}, atResume=${r.atResume})`);
  // At ~0.45 s the file is still in the 0..1 s (300 Hz) band.
  assert.ok(Math.abs(r.hz - 300) < 35, `expected ~300 Hz after resume, got ${r.hz} Hz`);
});

test('constant-level sound stays click-free across rapid pause/resume even when source.start is slow', async () => {
  const r = await page.run(async () => {
    const { Playback } = await import('/src/playback.js');
    const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
    const ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    const workletUrl = URL.createObjectURL(new Blob([
      'class Tap extends AudioWorkletProcessor { process(inputs) { const c = inputs[0]?.[0]; this.port.postMessage(c ? c.slice() : null); return true; } } registerProcessor("tap-const", Tap);',
    ], { type: 'text/javascript' }));
    await ctx.audioWorklet.addModule(workletUrl);
    URL.revokeObjectURL(workletUrl);
    const tap = new AudioWorkletNode(ctx, 'tap-const', { channelCount: 1, channelCountMode: 'explicit' });
    tap.connect(ctx.destination);
    let heard = [];
    tap.port.onmessage = ({ data }) => heard.push(data);
    const origConnect = AudioNode.prototype.connect;
    const origStart = AudioBufferSourceNode.prototype.start;
    AudioNode.prototype.connect = function (to, ...more) {
      if (to === ctx.destination && this !== tap && this instanceof GainNode) origConnect.call(this, tap);
      return origConnect.call(this, to, ...more);
    };
    AudioBufferSourceNode.prototype.start = function (...args) {
      const t0 = performance.now();
      while (performance.now() - t0 < 4) { /* simulate slow page */ }
      return origStart.apply(this, args);
    };
    try {
      const results = [];
      for (const gap of [0, 30, 80, 150]) {
        for (let round = 0; round < 3; round++) {
          const pb = new Playback({
            context: ctx, fromUs: 0, align: (us) => us, lengthUs: 60e6, hasSound: () => true,
            tellPlayhead() {}, onState() {}, onPicture() {},
            make: ({ onProgress }) => new Promise(() => {
              for (let i = 0; i < 16; i++) onProgress({ sound: [new Float32Array(9600).fill(0.9)], picturesUntilUs: 0, soundUntilUs: 3.2e6 });
              for (let i = 0; i < 30; i++) onProgress({ picture: { close() {} }, atUs: i * 33333, picturesUntilUs: (i + 1) * 33333, soundUntilUs: 3.2e6 });
            }),
          });
          const until = async (state) => {
            const t0 = performance.now();
            while (pb.state !== state && performance.now() - t0 < 3000) await wait(2);
          };
          await until('playing');
          await wait(110);
          heard = [];
          pb.pause();
          if (gap) await wait(gap);
          pb.resume();
          await until('playing');
          await wait(100);
          let was = null;
          let maxDiff = 0;
          for (const chunk of heard) {
            const samples = chunk ?? new Float32Array(128);
            for (let i = 0; i < samples.length; i++) {
              if (was !== null) {
                const d = Math.abs(samples[i] - was);
                if (d > maxDiff) maxDiff = d;
              }
              was = samples[i];
            }
          }
          results.push({ gap, round, maxDiff: Number(maxDiff.toFixed(4)) });
          pb.stop();
          await wait(60);
        }
      }
      return results;
    } finally {
      AudioNode.prototype.connect = origConnect;
      AudioBufferSourceNode.prototype.start = origStart;
      tap.disconnect();
      await ctx.close();
    }
  });
  for (const row of r) {
    assert.ok(row.maxDiff <= 0.015, `click on gap=${row.gap}ms round=${row.round}: max adjacent diff ${row.maxDiff}`);
  }
});

test('a user click wakes autoplay-blocked playback via resume() or pause()+resume()', async () => {
  const srcDir = new URL('../src/', import.meta.url);
  const html = (how) => `<!doctype html><title>t</title><button style="position:fixed;left:0;top:0;width:200px;height:200px">play</button><script type="module">
import { Playback } from '/src/playback.js';
const context = globalThis.context = new AudioContext({ sampleRate: 48000 });
const states = globalThis.states = [];
globalThis.pb = new Playback({
  context, fromUs: 0, align: (us) => us, lengthUs: 60e6, hasSound: () => true, tellPlayhead() {},
  onState(s) { states.push(s); }, onPicture() {},
  make: ({ onProgress }) => new Promise(() => {
    for (let i = 0; i < 20; i++) onProgress({ sound: [new Float32Array(9600).fill(0.2)], picturesUntilUs: 4e6, soundUntilUs: 4e6 });
    onProgress({ picture: { close() {} }, atUs: 0, picturesUntilUs: 4e6, soundUntilUs: 4e6 });
  }),
});
pb.done.catch(() => {});
setTimeout(() => { globalThis.before = [context.state, pb.state]; }, 400);
document.querySelector('button').onclick = () => { if ('${how}' !== 'resume') pb.pause(); pb.resume(); };
</script>`;
  const web = createServer(async (req, res) => {
    if (req.url.startsWith('/src/') && !req.url.includes('..')) {
      try {
        const body = await readFile(new URL(req.url.slice(5), srcDir), 'utf8');
        res.setHeader('content-type', 'text/javascript');
        return res.end(body);
      } catch {
        res.statusCode = 404;
        return res.end();
      }
    }
    res.setHeader('content-type', 'text/html');
    res.end(html(req.url === '/pause-resume' ? 'pause+resume' : 'resume'));
  }).listen(0, '127.0.0.1');
  await new Promise((resolve) => web.once('listening', resolve));
  const gated = await launch({ args: ['--no-sandbox', '--autoplay-policy=document-user-activation-required'] });
  const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
  try {
    for (const how of ['resume', 'pause-resume']) {
      const p = await gated.page(`http://127.0.0.1:${web.address().port}/${how}`);
      await wait(700);
      await p.mouse('mousePressed', 50, 50);
      await wait(30);
      await p.mouse('mouseReleased', 50, 50);
      const deadline = Date.now() + 10_000;
      let beforeClick;
      let afterClick;
      while (Date.now() < deadline) {
        [beforeClick, afterClick] = await p.run(() => [
          globalThis.before,
          [globalThis.context.state, globalThis.pb.state, Math.round(globalThis.pb.positionUs / 1000)],
        ]);
        if (afterClick[0] === 'running' && afterClick[1] === 'playing' && afterClick[2] > 300) break;
        await wait(100);
      }
      assert.deepEqual(beforeClick, ['suspended', 'waiting'], `${how}: expected suspended/waiting before click, got ${beforeClick}`);
      assert.equal(afterClick[0], 'running', `${how}: expected context running after click, got ${afterClick}`);
      assert.equal(afterClick[1], 'playing', `${how}: expected playback playing after click, got ${afterClick}`);
      assert.ok(afterClick[2] > 300, `${how}: expected playback to advance after click, got ${afterClick[2]} ms`);
    }
  } finally {
    await gated.close();
    web.close();
  }
});

test('an engine is closed while the sound waits for a device or a click', async () => {
  const r = await page.run(async () => {
    // Without either, `resume` is not answered; closing the context turns it down.
    const { resume, close } = AudioContext.prototype;
    const [waiting, unhandled] = [[], []];
    const note = (event) => {
      event.preventDefault();
      unhandled.push(event.reason.message);
    };
    addEventListener('unhandledrejection', note);
    AudioContext.prototype.resume = () => new Promise((_, reject) => waiting.push(reject));
    AudioContext.prototype.close = function () {
      for (const reject of waiting) reject(new Error('closed'));
      return close.call(this);
    };
    try {
      const engine = new Engine();
      const media = await engine.open(await (await fetch('/media/mpeg4.mp4')).blob());
      const playback = media.play({}, { onPicture: (picture) => picture.close() });
      while (!playback.waking) await new Promise((resolve) => setTimeout(resolve, 20));
      const { state } = playback;
      engine.close();
      const end = await playback.done;
      await new Promise((resolve) => setTimeout(resolve, 100));
      return [state, end, waiting.length, unhandled];
    } finally {
      Object.assign(AudioContext.prototype, { resume, close });
      removeEventListener('unhandledrejection', note);
    }
  });
  assert.deepEqual(r, ['waiting', 'stopped', 2, []]);
});

test('a file says whether its picture can be decoded', async () => {
  const found = await page.run(async () => {
    const [good, bad] = [await load('mpeg4.mp4'), await load('snow.mkv')];
    const why = await bad.frame(0).then(() => 'none', (error) => error.reason);
    const silent = await load('silent-snow.mkv');
    return [good.video.decodable, bad.video.decodable, bad.video.codec, bad.audio.decodable, why, (await bad.peaks(4)).length, silent.video.decodable, silent.audio];
  });
  assert.deepEqual(found, [true, false, 'snow', true, 'no-decoder', 4, false, null]);
});

test('errors say why', async () => {
  const reasons = await page.run(async () => {
    const why = (work) => work.then(() => 'none', (error) => error.reason);
    const media = await load('mpeg4.mp4');
    return [
      await why(load('text.mp4')),
      await why(media.export({ parts: [] })),
      await why(media.export({ parts: [{ startUs: 5e6, endUs: 4e6 }] })),
      await why(media.export({ parts: [{ startUs: 0, endUs: 1e6, speed: 99 }] })),
      await why(media.plan({ colour: 1 })),
      await why(media.plan({ look: 'toString' })),
      await why(media.plan({ aspect: 0 })),
      await why(media.frame(0, { edit: { tilt: 50 } })),
      await why(media.plan({ parts: [{ startUs: 0, endUs: 1e6, zoom: 9 }] })),
      await why(media.plan({ parts: [{ startUs: 0, endUs: 1e6, aspect: 1 }] })),
    ];
  });
  assert.deepEqual(reasons, ['not-a-video', ...Array(9).fill('bad-edit')]);
});

test('closing a file waits for the picture that the browser is copying', async () => {
  await browserFile();
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('h264.mp4'));
    const log = [];
    engine.fail('screen', { fault: 'hold' });
    const held = engine.told('screen', 'held');
    const copied = engine.told('screen', 'copied').then(() => log.push('copied'));
    let given = 0;
    const strip = media.thumbnails(Array.from({ length: 50 }, (_, i) => i * 1e5), ({ bitmap }) => {
      bitmap.close();
      given++;
    }).then(() => 'finished', (error) => error.reason);
    await held;
    const closed = media.close().then(() => log.push('closed'));
    await new Promise((resolve) => setTimeout(resolve, 300));
    engine.fail('screen', { fault: 'release' });
    await Promise.all([copied, closed]);
    const other = await engine.open(await bytes('h264.mp4'));
    const good = (await other.frame(1e6)).width;
    const why = await strip;
    engine.close();
    return { log, why, given, good };
  });
  assert.deepEqual(r, { log: ['copied', 'closed'], why: 'cancelled', given: 0, good: 640 });
});

test('after a crash there is a new FFmpeg, and open files stay open', async () => {
  const r = await page.run(async () => {
    const engine = faulty({ decode: 'ffmpeg', encode: 'ffmpeg' });
    const [media, other] = [await engine.open(await bytes('mpeg4.mp4')), await engine.open(await bytes('silent.mp4'))];
    const shot = async () => base64(pixels(await media.frame(3e6)));
    const why = (work) => work.then(() => 'none', (error) => error.reason);
    const before = await shot();
    await other.frame(0);
    engine.fail('screen', { fault: 'crash' });
    const crashed = [await why(media.frame(2e6))];
    const same = (await shot()) === before;
    const width = (await other.frame(1e6)).width;
    engine.fail('screen', { fault: 'crash' });
    crashed.push(await why(media.peaks(4)));
    const peaks = (await media.peaks(4)).length;
    // A strip that is being made when the crash comes to someone else is not hurt.
    let given = 0;
    const strip = why(media.thumbnails(Array.from({ length: 30 }, (_, i) => i * 2e5), () => ++given === 3 && (engine.fail('screen', { fault: 'crash' }), other.frame(1.5e6).catch(() => {}))));
    const stripWas = await strip;
    engine.fail('exporter', { fault: 'crash' });
    const edit = { parts: [{ startUs: 0, endUs: 1e6 }] };
    crashed.push(await why(media.export(edit)));
    const { bytes: size } = await media.export(edit);
    await media.close();
    engine.close();
    return { crashed, same, width, peaks, strip: [stripWas, given], exported: size > 0 };
  });
  const [strip, given] = r.strip;
  assert.ok((strip === 'none' && given === 30) || strip === 'failed', `${r.strip}`); // it may be the one that crashes
  delete r.strip;
  assert.deepEqual(r, { crashed: ['failed', 'failed', 'failed'], same: true, width: 320, peaks: 4, exported: true });
});

test('a picture that failed is not the last one', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const why = (work) => work.then((bitmap) => bitmap.width, (error) => error.reason);
    const out = [];
    engine.fail('screen', { fault: 'unreadable' });
    out.push(await why(media.frame(1e6)), await why(media.frame(1e6)));
    // One that the browser says it decodes and cannot, nor can FFmpeg: the reason stays the same.
    const claimed = await engine.open(await bytes('snow.mkv'));
    out.push(await why(claimed.frame(0)), await why(claimed.frame(0)));
    engine.close();
    return out;
  });
  assert.deepEqual(r, ['file-gone', 640, 'no-decoder', 'no-decoder']);
});

test('an export stays until a later one is done or the page lets go of it', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const files = async () => {
      const names = await storedNames();
      return names.length;
    };
    const readable = (file) => file.arrayBuffer().then((b) => b.byteLength === file.size && b.byteLength > 0, () => false);
    const edit = { parts: [{ startUs: 0, endUs: 1e6 }] };
    const others = await files();
    const first = await media.export(edit);
    const out = [first.storedIn, await readable(first.file)];
    const abort = new AbortController();
    out.push(await media.export({}, { signal: abort.signal, onProgress: () => abort.abort() }).catch((error) => error.reason), await readable(first.file));
    engine.fail('exporter', { fault: 'unreadable' });
    out.push(await media.export(edit).catch((error) => error.reason), await readable(first.file));
    engine.exporter.stop({ reason: 'cancelled', message: 'As when it does not answer.' });
    const again = new AbortController();
    out.push(await media.export({}, { signal: again.signal, onProgress: () => again.abort() }).catch((error) => error.reason), await readable(first.file), (await files()) - others);
    const second = await media.export(edit);
    out.push(await readable(second.file), await readable(first.file), (await files()) - others);
    await second.release();
    out.push(await readable(second.file), (await files()) - others);
    engine.close();
    return out;
  });
  assert.deepEqual(r, ['private', true, 'cancelled', true, 'file-gone', true, 'cancelled', true, 1, true, false, 1, false, 0]);
});

test('the wait for a private file starts after flushing and before closing, then uses a fresh directory', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const order = [];
    try {
      const media = await engine.open(await bytes('mpeg4.mp4'));
      engine.exporter.worker.addEventListener('message', ({ data }) => {
        if (data.progress?.closing) order.push('wait');
        if (data.fault) order.push(data.fault);
      });
      engine.fail('exporter', { fault: 'trace-file' });
      const result = await media.export({ parts: [{ startUs: 0, endUs: 2e5 }] });
      await result.release();
      return order;
    } finally {
      engine.close();
    }
  });
  assert.deepEqual(r, ['flushed-file', 'wait', 'closed-file', 'new-root']);
});

test('temporary files use their own bucket when available and fall back when it cannot be opened', async () => {
  const r = await page.run(async () => {
    const engine = new Engine();
    try {
      const media = await engine.open(await bytes('mpeg4.mp4'));
      const root = await navigator.storage.getDirectory();
      const edit = { parts: [{ startUs: 0, endUs: 2e5 }] };
      const first = await media.export(edit);
      const buckets = navigator.storageBuckets;
      const own = buckets ? await buckets.open('pion-ffmpeg') : null;
      const dir = own ? await own.getDirectory() : root;
      const locked = own
        ? await dir.removeEntry(first.file.name + '.lock').then(() => false, (e) => e.name === 'NoModificationAllowedError')
        : (await navigator.locks.query()).held.some((one) => one.name === first.file.name);
      const kept = (where, file) => where.getFileHandle(file.name).then(() => true, () => false);
      const inBucket = await kept(dir, first.file);
      const inRoot = await kept(root, first.file);
      Object.defineProperty(navigator, 'storageBuckets', { configurable: true, value: {
        async open() {
          delete navigator.storageBuckets;
          throw new Error('unavailable');
        },
      } });
      const second = await media.export(edit);
      delete navigator.storageBuckets;
      const saved = await kept(root, second.file);
      await second.release();
      const leftovers = [];
      for await (const name of dir.keys()) if (name.startsWith(first.file.name)) leftovers.push(name);
      return [inBucket, inRoot === !buckets, locked, saved, await kept(root, second.file), leftovers];
    } finally {
      delete navigator.storageBuckets;
      engine.close();
    }
  });
  assert.deepEqual(r, [true, true, true, true, false, []]);
});

test('a new page with no Web Locks in common leaves both the export and the cleaned speech alone', async () => {
  const result = await page.run(async () => {
    if (!navigator.storageBuckets) return null;
    const { sweepPrivate } = await import('/src/files.js');
    const engine = new Engine();
    try {
      const media = await engine.open(await bytes('mpeg4.mp4'));
      const wav = await media.denoise();
      const film = await media.export({ parts: [{ startUs: 0, endUs: 2e5 }] });
      const root = await (await navigator.storageBuckets.open('pion-ffmpeg')).getDirectory();
      const orphan = 'pion-ffmpeg-export-' + crypto.randomUUID();
      const left = [orphan + '.mp4', orphan + '.mp4.lock', orphan + '.mp4.lock.crswap', orphan + '.wav.lock', orphan + '.gif'];
      for (const name of left) await root.getFileHandle(name, { create: true });
      const query = navigator.locks.query;
      try {
        navigator.locks.query = async () => ({ held: [] });
        await sweepPrivate(root, true);
      } finally {
        navigator.locks.query = query;
      }
      const readable = (file) => file.slice(-1).arrayBuffer().then((b) => b.byteLength, () => 0);
      const remaining = [];
      for await (const name of root.keys()) if (name.startsWith(orphan)) remaining.push(name);
      const out = [film.storedIn, await readable(film.file), await readable(wav), remaining];
      await film.release();
      return out;
    } finally {
      engine.close();
    }
  });
  if (result) assert.deepEqual(result, ['private', 1, 1, []]);
});

test('an export survives a sweep between creating and holding its marker', async () => {
  const result = await page.run(async () => {
    if (!navigator.storageBuckets || !FileSystemFileHandle.prototype.createWritable) return null;
    const { sweepPrivate } = await import('/src/files.js');
    const root = await (await navigator.storageBuckets.open('pion-ffmpeg')).getDirectory();
    const engine = new Engine();
    const prototype = FileSystemFileHandle.prototype;
    const { createWritable } = prototype;
    let held;
    try {
      const media = await engine.open(await bytes('mpeg4.mp4'));
      prototype.createWritable = async function (...args) {
        if (this.name.endsWith('.mp4.lock')) {
          held = this.name;
          await sweepPrivate(root, true);
          await root.getFileHandle(held).then(() => { throw new Error('marker still there'); }, (error) => {
            if (error.name !== 'NotFoundError') throw error;
          });
        }
        return createWritable.apply(this, args);
      };
      const film = await media.export({ parts: [{ startUs: 0, endUs: 2e5 }] });
      await sweepPrivate(root, true);
      const out = [film.storedIn, held === film.file.name + '.lock', (await film.file.slice(-1).arrayBuffer()).byteLength];
      await film.release();
      for await (const name of root.keys()) if (name.startsWith(film.file.name)) out.push(name);
      return out;
    } finally {
      prototype.createWritable = createWritable;
      engine.close();
    }
  });
  if (result) assert.deepEqual(result, ['private', true, 1]);
});

test('a page that kept only the file can still read it after the engine is collected', async () => {
  const tab = await chrome.page(`http://127.0.0.1:${server.address().port}/test/engine.html`);
  try {
    await tab.until(() => window.ready);
    const size = await tab.run(async () => {
      const own = new Engine();
      try {
        const media = await own.open(await (await fetch('/media/mpeg4.mp4')).blob());
        const result = await media.export({ parts: [{ startUs: 0, endUs: 2e5 }] });
        window.saved = result.file;
        return result.storedIn === 'private' ? result.bytes : 0;
      } finally {
        own.close();
      }
    });
    assert.ok(size > 0);
    await tab.send('HeapProfiler.collectGarbage');
    const read = await tab.run(async () => {
      const { sweepPrivate } = await import('/src/files.js');
      await sweepPrivate();
      return (await saved.arrayBuffer()).byteLength;
    });
    assert.equal(read, size);
  } finally {
    await tab.send('Page.close');
  }
});

test('stalled cleanup after a write failure cannot block the next export', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const edit = { parts: [{ startUs: 0, endUs: 2e6 }] };
    const timeout = window.setTimeout;
    const clear = window.clearTimeout;
    const stop = new AbortController();
    const guard = timeout(() => stop.abort(), 5000);
    try {
      const first = await media.export(edit);
      engine.fail('exporter', { fault: 'flush', how: 'QuotaExceededError' });
      engine.fail('exporter', { fault: 'no-cleanup' });
      window.setTimeout = (f, ms, ...args) => timeout(f, ms === 30_000 ? 150 : ms, ...args);
      const error = await why(() => media.export(edit, { signal: stop.signal }));
      clear(guard);
      window.setTimeout = timeout;
      const good = (await first.file.arrayBuffer()).byteLength === first.bytes;
      const next = await media.export(edit);
      const read = (await next.file.arrayBuffer()).byteLength === next.bytes;
      await next.release();
      return [error, good, read];
    } finally {
      clear(guard);
      window.setTimeout = timeout;
      engine.close();
    }
  });
  assert.deepEqual(r, ['file-gone', true, true]);
});

test('a retry has no timer left over from closing the first attempt', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const timers = new Set();
    const timeout = window.setTimeout;
    const clear = window.clearTimeout;
    const after = [];
    try {
      window.setTimeout = (f, ms, ...args) => {
        const id = timeout(f, ms, ...args);
        if (ms === 30_000) timers.add(id);
        return id;
      };
      window.clearTimeout = (id) => {
        timers.delete(id);
        clear(id);
      };
      engine.exporter.worker.addEventListener('message', ({ data }) => {
        if (data.progress?.closing !== undefined) after.push(timers.size);
      });
      engine.fail('exporter', { fault: 'reorder', always: true });
      const result = await media.export({ parts: [{ startUs: 0, endUs: 2e6 }] });
      await result.release();
      return [result.encodedBy, after, timers.size];
    } finally {
      window.setTimeout = timeout;
      window.clearTimeout = clear;
      engine.close();
    }
  });
  assert.equal(r[0], 'ffmpeg');
  assert.ok(r[1].length >= 3);
  assert.deepEqual(r[1], r[1].map((_, i) => 1 - i % 2));
  assert.equal(r[2], 0);
});

test('a private export is read before it replaces the last good one, even when the browser stalls at close', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const edit = { parts: [{ startUs: 0, endUs: 2e5 }] };
    const first = await media.export(edit);
    const files = await storedFiles();
    const out = [];
    const timeout = window.setTimeout;
    try {
      for (const how of ['empty', 'short', 'gone', 'hang']) {
        engine.fail('exporter', { fault: 'receipt', how });
        // Shorten only the wait for the reply. A missing deadline also fails this test.
        if (how === 'hang') window.setTimeout = (f, ms, ...args) => timeout(f, ms === 30_000 ? 100 : ms, ...args);
        const stop = new AbortController();
        const guard = timeout(() => stop.abort(), 5000);
        const result = await media.export(edit, { signal: stop.signal }).catch((e) => e);
        clearTimeout(guard);
        window.setTimeout = timeout;
        out.push([how, result.reason, result.outside, await storedFiles() === files, (await first.file.arrayBuffer()).byteLength === first.bytes]);
      }
      const next = await media.export(edit);
      out.push([next.storedIn, (await next.file.arrayBuffer()).byteLength === next.bytes, await storedFiles() !== files]);
      await next.release();
    } finally {
      window.setTimeout = timeout;
      engine.close();
    }
    return out;
  });
  assert.deepEqual(r, [
    ...['empty', 'short', 'gone', 'hang'].map((how) => [how, 'file-gone', 'storage', true, true]),
    ['private', true, true],
  ]);
});

test('a private file must stay readable through cleanup and checking it can be cancelled', async () => {
  const r = await page.run(async () => {
    const engine = new Engine();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const edit = { parts: [{ startUs: 0, endUs: 2e5 }] };
    const first = await media.export(edit);
    const stop = new AbortController();
    let removed = false;
    const release = engine.exported;
    engine.exported = async () => {
      await release();
      removed = true;
    };
    const slice = Blob.prototype.slice;
    Blob.prototype.slice = function (...args) {
      const part = slice.apply(this, args);
      if (part.size === 1 && this.name?.startsWith('pion-ffmpeg-export-')) {
        if (removed) return new Blob([]);
        if (!stop.signal.aborted) {
          queueMicrotask(() => stop.abort());
          part.arrayBuffer = () => new Promise(() => {});
        }
      }
      return part;
    };
    try {
      const cancelled = await why(() => media.export(edit, { signal: stop.signal }));
      const kept = !removed && (await first.file.arrayBuffer()).byteLength === first.bytes;
      const lost = await why(() => media.export(edit));
      return [cancelled, kept, removed, lost];
    } finally {
      Blob.prototype.slice = slice;
      await first.release();
      engine.close();
    }
  });
  assert.deepEqual(r, ['cancelled', true, true, 'file-gone']);
});

test('private exports are removed through the current directory, including when a page releases one twice', async () => {
  const r = await page.run(async () => {
    const engine = new Engine();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const edit = { parts: [{ startUs: 0, endUs: 2e5 }] };
    // Force the default directory on the page. The worker must honour that choice.
    Object.defineProperty(navigator, 'storageBuckets', { configurable: true, value: undefined });
    const storage = navigator.storage;
    const get = storage.getDirectory;
    const removed = [];
    let generation = 1;
    storage.getDirectory = async () => {
      const dir = await get.call(storage);
      const remove = dir.removeEntry.bind(dir);
      const opened = generation;
      dir.removeEntry = async (name) => {
        removed.push([opened, generation]);
        return remove(name);
      };
      return dir;
    };
    try {
      const first = await media.export(edit);
      generation++;
      const next = await media.export(edit);
      await first.release();
      generation++;
      await Promise.all([next.release(), next.release()]);
      return removed;
    } finally {
      delete navigator.storageBuckets;
      delete storage.getDirectory;
      engine.close();
    }
  });
  assert.deepEqual(r, [[2, 2], [3, 3]]);
});

test('a refused WAV releases its FFmpeg job and a second attempt works', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    try {
      const media = await engine.open(await bytes('mpeg4.mp4'));
      const seen = [];
      engine.screen.worker.addEventListener('message', ({ data }) => {
        if (data.fault) seen.push(data.fault);
      });
      engine.fail('screen', { fault: 'store', how: 'NotFoundError' });
      const why = await media.denoise().then(() => 'none', (error) => [error.reason, error.outside]);
      const again = await media.denoise();
      return [why, seen, again.size > 44];
    } finally {
      engine.close();
    }
  });
  assert.deepEqual(r, [['file-gone', 'storage'], ['met', 'closed-job'], true]);
});

test('closing the private handle mid-write loses that file alone', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    try {
      const media = await engine.open(await bytes('mpeg4.mp4'));
      const edit = { parts: [{ startUs: 0, endUs: 1e6 }] };
      const before = await media.export(edit);
      engine.fail('exporter', { fault: 'lose-file' });
      const why = await media.export(edit).then(() => 'none', (error) => [error.reason, error.outside]);
      const kept = (await before.file.arrayBuffer()).byteLength === before.bytes;
      const next = await media.export(edit);
      await next.release();
      return [why, kept, next.bytes > 0];
    } finally {
      engine.close();
    }
  });
  assert.deepEqual(r, [['file-gone', 'storage'], true, true]);
});

test('cancelling while a lost private file is being removed still counts as a cancellation', async () => {
  await browserFile();
  const result = await page.run(async () => {
    const engine = faulty();
    try {
      const media = await engine.open(await bytes('h264.mp4'));
      const whole = { copy: 'auto', videoBitRate: 1e9 };
      const previous = await media.export({}, whole);
      const lost = (who, make) => {
        engine.fail(who, { fault: 'lose-file' });
        return make().then(() => 'none', (error) => [error.reason, error.outside ?? null]);
      };
      const cancelled = async (who, make) => {
        const removing = engine.told(who, 'removing');
        engine.fail(who, { fault: 'hold-cleanup' });
        const stop = new AbortController();
        const done = lost(who, () => make(stop.signal));
        // Wait for the actual removal, without relying on how long it takes to write the file.
        await Promise.race([removing, done.then(() => { throw new Error('no cleanup'); })]);
        // The page can report cancellation on its own. Check what the worker sends too.
        const { worker } = engine[who];
        const reply = new Promise((resolve, reject) => {
          const timer = setTimeout(() => reject(new Error('no reply after cleanup')), 10_000);
          worker.addEventListener('message', function answer({ data }) {
            if (!data.error) return;
            worker.removeEventListener('message', answer);
            clearTimeout(timer);
            resolve(data.error.reason);
          });
        });
        stop.abort();
        engine.fail(who, { fault: 'release' });
        return Promise.all([done, reply]);
      };
      const copy = await lost('exporter', () => media.export({}, whole));
      const duringCopy = await cancelled('exporter', (signal) => media.export({}, { ...whole, signal }));
      const duringEncode = await cancelled('exporter', (signal) => media.export({}, { copy: 'never', signal }));
      const wav = await lost('screen', () => media.denoise());
      const duringWav = await cancelled('screen', (signal) => media.denoise({ signal }));
      const kept = (await previous.file.arrayBuffer()).byteLength === previous.bytes;
      await previous.release();
      const again = (await media.denoise()).size > 44;
      return { copied: previous.copied && !previous.patch, copy, duringCopy, duringEncode, wav, duringWav, kept, again };
    } finally {
      engine.close();
    }
  });
  const gone = ['file-gone', 'storage'];
  const stopped = ['cancelled', null];
  assert.deepEqual(result, {
    copied: true, copy: gone, duringCopy: [stopped, 'cancelled'], duringEncode: [stopped, 'cancelled'],
    wav: gone, duringWav: [stopped, 'cancelled'], kept: true, again: true,
  });
});

test('a cancellation on the page can overtake the worker’s report of a lost file', async () => {
  await browserFile();
  const result = await page.run(async () => {
    const engine = faulty();
    try {
      const media = await engine.open(await bytes('h264.mp4'));
      const whole = { copy: 'auto', videoBitRate: 1e9 };
      const previous = await media.export({}, whole);
      const stop = new AbortController();
      // The worker has already sent the error. Cancel before the page handles its message.
      engine.exporter.worker.addEventListener('message', ({ data }) => {
        if (data.error?.reason === 'file-gone') stop.abort();
      }, { capture: true });
      engine.fail('exporter', { fault: 'lose-file' });
      const reason = await why(() => media.export({}, { ...whole, signal: stop.signal }));
      const kept = (await previous.file.arrayBuffer()).byteLength === previous.bytes;
      const next = await media.export({}, whole);
      await next.release();
      return [stop.signal.aborted, reason, kept, next.bytes > 0];
    } finally {
      engine.close();
    }
  });
  assert.deepEqual(result, [true, 'cancelled', true, true]);
});

test('an export that cannot be written says why, leaves nothing and keeps the one before', async () => {
  const r = await page.run(async () => {
    const root = await navigator.storage.getDirectory();
    const files = async () => {
      return (await storedNames()).join();
    };
    const out = [];
    const chosen = await root.getFileHandle('chosen-before.mp4', { create: true });
    const old = await chosen.createWritable();
    await old.write('what was there before');
    await old.close();
    const edit = { parts: [{ startUs: 0, endUs: 1e6 }] };
    for (const prefer of [undefined, { decode: 'ffmpeg', encode: 'ffmpeg' }]) {
      const engine = faulty(prefer);
      const media = await engine.open(await bytes('mpeg4.mp4'));
      const first = await media.export(edit);
      const whole = await first.file.arrayBuffer().then((b) => b.byteLength);
      const before = await files();
      for (const [fault, how, handle] of [
        ['write', 'short'], ['write', 'QuotaExceededError'], ['write', 'InvalidStateError'], ['flush', 'QuotaExceededError'], ['store', 'InvalidStateError'],
        ['write', 'QuotaExceededError', chosen], ['write', 'InvalidStateError', chosen], ['finish', 'QuotaExceededError', chosen],
      ]) {
        const met = engine.told('exporter', 'met');
        engine.fail('exporter', { fault, how, after: whole >> 1 });
        const error = await media.export(edit, { handle }).then((done) => ({ reason: `none, ${done.storedIn}` }), (e) => e);
        const { written } = await met;
        out.push({
          what: `${fault} ${how} ${handle ? 'chosen' : 'private'} ${prefer ? 'ffmpeg' : 'browser'}`, reason: error.reason, message: error.message, written,
          same: (await files()) === before, first: await first.file.arrayBuffer().then((b) => b.byteLength === whole, () => false),
          chosen: await (await chosen.getFile()).text(),
        });
      }
      const next = await media.export(edit); // the worker is still good
      out.push({ next: next.bytes > 0, storedIn: next.storedIn, fellBack: next.fellBack });
      await next.release();
      engine.close();
    }
    await root.removeEntry('chosen-before.mp4');
    return out;
  });
  const failed = r.filter((one) => one.what);
  assert.equal(failed.length, 16);
  for (const { what, reason, message, written, same, first, chosen } of failed) {
    assert.equal(reason, /short|Quota/.test(what) ? 'no-space' : 'failed', `${what}: ${message}`);
    assert.match(message, /short/.test(what) ? /The disk is full/ : /As the test wants it/, what);
    if (what.startsWith('write')) assert.ok(written > 0, `${what}: some of it was written before`);
    assert.deepEqual([same, first, chosen], [true, true, 'what was there before'], what);
  }
  assert.deepEqual(r.filter((one) => !one.what), Array(2).fill({ next: true, storedIn: 'private', fellBack: null }));
});

test('an engine that is closed while it exports takes away what it wrote', async () => {
  const r = await page.run(async () => {
    const before = await storedFiles();
    const engine = new Engine({ prefer: { decode: 'ffmpeg', encode: 'ffmpeg' } });
    const media = await engine.open(await bytes('mpeg4.mp4'));
    let half;
    const written = new Promise((resolve) => (half = resolve));
    const exporting = why(() => media.export({ parts: Array(20).fill({ startUs: 0, endUs: 6e6 }) }, { onProgress: ({ progress }) => progress > 0.05 && half() }));
    await written;
    const during = (await storedFiles()) !== before;
    engine.close();
    return [during, await exporting, (await storedFiles()) === before];
  });
  assert.deepEqual(r, [true, 'cancelled', true]);
});

test('an engine that is closed as an export begins does not begin it', async () => {
  const r = await page.run(async () => {
    const before = await storedFiles();
    const engine = new Engine();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const exporting = why(() => media.export({ parts: [{ startUs: 0, endUs: 1e6 }] }));
    await Promise.resolve();
    engine.close();
    const out = [await exporting, engine.exporter.worker === undefined, (await storedFiles()) === before];
    engine.exporter.stop({ reason: 'closed', message: 'In case it began.' });
    return out;
  });
  assert.deepEqual(r, ['closed', true, true]);
});

test('an export leaves the files of the page alone', async () => {
  const left = await page.run(async () => {
    const root = await navigator.storage.getDirectory();
    const names = ['export-mine.mp4', 'export-settings.json'];
    for (const name of names) await root.getFileHandle(name, { create: true });
    const media = await load('mpeg4.mp4');
    await (await media.export({ parts: [{ startUs: 0, endUs: 2e5 }] })).release();
    const there = (await storedFiles()).split(',');
    const out = names.map((name) => there.includes(name));
    for (const name of names) await root.removeEntry(name).catch(() => {});
    return out;
  });
  assert.deepEqual(left, [true, true]);
});

test('an encoder that puts pictures out of order is not the end of the export', async () => {
  for (const [always, by, codec] of [[false, 'browser', 'h264'], [true, 'ffmpeg', 'mpeg4']]) {
    const r = await exported('mpeg4.mp4', `reordered-${by}.mp4`, { parts: [{ startUs: 0, endUs: 2 * S }] }, {}, { fault: 'reorder', always });
    assert.deepEqual([r.encodedBy, r.video.codec_name, r.video.nb_read_frames, typeof r.fellBack], [by, codec, '50', 'string']);
  }
});

// Where the pictures are few and far between, a cut falls into the time of one.
const nameOf = (r, g, b) => (r > 128 && g > 128 && b > 128 ? 'white' : r > 128 ? 'red' : g > 128 ? 'green' : b > 128 ? 'blue' : 'black');
async function colours(name, edit, by) {
  const r = await exported(name, `${name}-${by}.mp4`, edit, {}, by);
  const { stdout } = await ffmpeg('-i', r.path, '-vf', 'scale=1:1:flags=area,format=rgb24', '-f', 'rawvideo', '-');
  const inFile = Array.from({ length: stdout.length / 3 }, (_, i) => nameOf(...stdout.subarray(i * 3, i * 3 + 3)));
  const shown = await page.run(async (name, edit, by, nameOf) => {
    nameOf = eval(nameOf);
    const media = await load(name, by);
    const look = (picture) => {
      const c = new OffscreenCanvas(1, 1).getContext('2d');
      c.drawImage(picture, 0, 0, 1, 1);
      picture.close();
      return nameOf(...c.getImageData(0, 0, 1, 1).data);
    };
    const { fps } = media.video;
    const count = Math.round((media.lengthUs(edit) * fps) / 1e6);
    const [frames, played] = [[], []];
    for (let i = 0; i < count; i++) {
      const bitmap = await media.frame((i * 1e6) / fps + 1, { edit });
      frames.push(bitmap === null ? 'nothing' : look(bitmap));
    }
    const playback = media.play(edit, { onPicture: (picture, us) => played.push([Math.round((us * fps) / 1e6), look(picture)]) });
    await playback.done;
    await media.close();
    return { frames, played, durationUs: media.durationUs };
  }, name, edit, by, String(nameOf));
  return { inFile, ...shown };
}

for (const by of ['browser', 'ffmpeg']) {
  test(`a cut into a picture that stays for long, by ${by}`, async () => {
    const edit = { parts: [{ startUs: 3.5 * S, endUs: 3.8 * S }, { startUs: 1.5 * S, endUs: 2.5 * S, speed: 2 }, { startUs: 5 * S, endUs: 5.2 * S }] };
    const r = await colours('stills.mkv', edit, by);
    const due = r.inFile.map((_, i) => {
      const s = i / r.inFile.length + 1e-6;
      return s < 0.3 ? 'green' : s < 0.55 ? 'red' : s < 0.8 ? 'green' : 'blue';
    });
    assert.ok(Math.abs(r.inFile.length - 30) <= 1, `${r.inFile.length} frames`);
    assert.deepEqual(r.inFile, due);
    assert.deepEqual(r.frames, r.inFile);
    for (const [i, colour] of r.played) assert.equal(colour, r.inFile[i], `frame ${i} as it is played`);
  });
}

/** How light each picture is, in steps of `order.mp4`: their numbers there. */
const numbersOf = async (path) => {
  const { stdout } = await ffmpeg('-i', path, '-vf', 'scale=1:1:flags=area,format=gray', '-f', 'rawvideo', '-');
  return [...stdout].map((light) => Math.round(((light * 219) / 255 - 4) / 4));
};
const range = (from, until) => Array.from({ length: until - from }, (_, i) => from + i);

// An AVI has no word on when each of them is shown. FFmpeg's decoder shows them all by two later there, as many as it holds back, and so do we; the first
// one is on screen until then.
for (const [film, later] of [['order.mp4', 0], ['order.avi', 2]]) for (const by of ['browser', 'ffmpeg']) {
  test(`pictures that are stored in another order than they are shown, ${later ? 'in an AVI, which does not say so, ' : ''}by ${by}`, async () => {
    // Always encoded by FFmpeg: that of the browser may be off by half a step.
    const engine = by === 'browser' ? 'decoder' : by;
    const numbers = (from, until) => range(from, until).map((i) => Math.max(0, i - later));
    const whole = await exported(film, `${film}-${by}.mp4`, {}, {}, engine);
    assert.equal(whole.decodedBy, by);
    assert.deepEqual(await numbersOf(whole.path), numbers(0, 50 + later));
    // Parts that begin and end anywhere between key pictures, and go back.
    const edit = { parts: [[27, 43], [3, 9], [11, 30]].map(([from, until]) => ({ startUs: from * 40000, endUs: until * 40000 })) };
    const due = [...numbers(27, 43), ...numbers(3, 9), ...numbers(11, 30)];
    const parts = await exported(film, `${film}-parts-${by}.mp4`, edit, {}, engine);
    assert.equal(parts.decodedBy, by);
    assert.deepEqual(await numbersOf(parts.path), due);
    const r = await page.run(async (film, edit, count, prefer) => {
      const engine = faulty(prefer);
      const media = await engine.open(await bytes(film));
      const number = (picture) => {
        const c = new OffscreenCanvas(1, 1).getContext('2d');
        c.drawImage(picture, 0, 0, 1, 1);
        picture.close();
        return Math.round(((c.getImageData(0, 0, 1, 1).data[0] * 219) / 255 - 4) / 4);
      };
      const [frames, played] = [[], []];
      for (let i = 0; i < count; i++) frames.push(number(await media.frame(i * 40000, { edit })));
      const playback = media.play(edit, { onPicture: (picture, us, size) => played.push([us / 40000, number(picture), size.width, size.height]) });
      const how = await playback.done;
      const decoded = [(await engine.counts('screen')).decoded, (await engine.counts('player')).decoded];
      engine.close();
      return { frames, played, how, decoded };
    }, film, edit, due.length, by === 'ffmpeg' ? { decode: 'ffmpeg' } : {});
    assert.deepEqual(r.frames, due);
    assert.ok(r.how === 'ended' && r.played.length > 5);
    for (const [i, number, ...size] of r.played) assert.deepEqual([number, size], [due[i], [160, 96]], `frame ${i} as it is played`);
    assert.deepEqual(r.decoded.map((n) => n > 0), by === 'browser' ? [true, true] : [false, false]);
  });
}

/** What is seen of `name` with `edit` in each frame: in `media.frame`, as it plays, and in the thumbnails at 0 and 0.2 s. */
const seen = (name, edit, count, by) => page.run(async (name, edit, count, by) => {
  const media = await load(name, by);
  const number = (picture) => {
    const c = new OffscreenCanvas(1, 1).getContext('2d');
    c.drawImage(picture, 0, 0, 1, 1);
    picture.close();
    return Math.round(((c.getImageData(0, 0, 1, 1).data[0] * 219) / 255 - 4) / 4);
  };
  const [frames, thumbnails, played] = [[], [], []];
  for (let i = 0; i < count; i++) frames.push(await media.frame(i * 40000, { edit }).then(number, (error) => error.reason));
  await media.thumbnails([0, 2e5], ({ bitmap }) => thumbnails.push(bitmap && number(bitmap)));
  await media.play(edit, { onPicture: (picture, us) => played.push([us / 40000, number(picture)]) }).done;
  await media.close();
  return { frames, thumbnails, played };
}, name, edit, count, by);

for (const by of ['browser', 'ffmpeg']) {
  test(`before the first picture of a file that one is shown, by ${by}`, async () => {
    const at = (name) => join(dir, name);
    const [sound, picture] = [['-t', '1.9', '-i', at('beeps.wav')], ['-i', at('order.mp4')]];
    const both = ['-map', '0:a', '-map', '1:v', '-c:v', 'copy', '-c:a', 'aac'];
    await ffmpeg(...sound, '-itsoffset', '0.48', ...picture, ...both, at('late.mp4'));
    await ffmpeg(...sound, ...picture, ...both, at('together.mp4'));
    await ffmpeg('-i', at('together.mp4'), '-c', 'copy', at('copied.mkv')); // the sound begins 21 ms ahead there
    const engine = by === 'browser' ? 'decoder' : by; // FFmpeg encodes, see above
    const beeps = async (path) => {
      const { stdout } = await ffmpeg('-i', path, '-vn', '-ac', '1', '-ar', '8000', '-f', 's16le', '-');
      const loud = Array.from({ length: stdout.length >> 4 }, (_, ms) => range(0, 8).some((i) => Math.abs(stdout.readInt16LE((ms * 8 + i) * 2)) > 3000));
      return loud.flatMap((is, i) => (is && !loud.slice(Math.max(0, i - 100), i).includes(true) ? [i] : []));
    };
    const late = (i) => Math.max(0, i - 12);
    // Whole; then a part that ends before there is a picture, one across its beginning, and one after it.
    const parts = [[2, 7], [9, 20], [30, 40]];
    const cut = { parts: parts.map(([from, until]) => ({ startUs: from * 40000, endUs: until * 40000 })) };
    for (const [name, edit, due] of [
      ['late.mp4', {}, range(0, 62).map(late)],
      ['late.mp4', cut, parts.flatMap(([from, until]) => range(from, until).map(late))],
      ['copied.mkv', {}, null], // its first pictures do not say when they are decoded
    ]) {
      const out = await exported(name, `first-${by}-${name}.mp4`, edit, {}, engine);
      assert.equal(out.decodedBy, by);
      assert.ok(Math.abs(Number(out.video.start_time)) < 0.001, `${name} begins at ${out.video.start_time} s`);
      const inFile = await numbersOf(out.path);
      if (due) assert.deepEqual(inFile, due);
      else assert.deepEqual([...new Set(inFile)], range(0, 50));
      const r = await seen(name, edit, inFile.length, engine);
      assert.deepEqual(r.frames, inFile, name);
      assert.deepEqual(r.thumbnails, name === 'late.mp4' ? [0, 0] : [0, by === 'browser' ? inFile[5] : 0]);
      assert.deepEqual(r.played[0], [0, inFile[0]]);
      for (const [i, number] of r.played) assert.equal(number, inFile[i], `${name}: frame ${i} as it is played`);
      if (edit === cut) continue;
      const [heard, meant] = [await beeps(out.path), await beeps(at(name))];
      assert.ok(heard.length === 4 && heard.length === meant.length, `${name}: beeps at ${heard} instead of ${meant}`);
      for (const [i, ms] of heard.entries()) assert.ok(Math.abs(ms - meant[i]) <= 5, `${name}: beeps at ${heard} instead of ${meant}`);
    }
  });
}

test('playing waits for a first picture that begins seconds after the sound', async () => {
  const at = (name) => join(dir, name);
  await ffmpeg('-t', '4', '-i', at('beeps.wav'), '-itsoffset', '2.48', '-i', at('order.mp4'), '-map', '0:a', '-map', '1:v', '-c:v', 'copy', '-c:a', 'aac', at('later.mp4'));
  for (const by of ['decoder', 'ffmpeg']) {
    const r = await seen('later.mp4', {}, 1, by);
    assert.deepEqual([r.frames[0], r.played[0]], [0, [0, 0]], by);
    for (const [i, number] of r.played) assert.equal(number, Math.max(0, i - 62), `${by}: frame ${i}`);
  }
});

test('the first picture is shown in containers that begin with the sound, and where the first ones are damaged', async () => {
  const at = (name) => join(dir, name);
  const source = [...SOURCE.slice(0, 4), '-itsoffset', '-0.3', ...SOURCE.slice(4), '-t', '2'];
  await ffmpeg(...source, '-c:v', 'wmv2', '-c:a', 'wmav2', at('late.wmv'));
  await ffmpeg(...source, '-c:v', 'mpeg2video', '-c:a', 'mp2', at('late.mpg'));
  await ffmpeg(...source, '-c:v', 'mpeg2video', '-c:a', 'mp2', at('late.ts'));
  await ffmpeg('-i', at('order.mp4'), '-c:v', 'mpeg4', '-q:v', '2', '-g', '1', at('keys.mp4'));
  const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=pos,size', '-of', 'csv=p=0', at('keys.mp4')]);
  const broken = await readFile(at('keys.mp4'));
  for (const line of stdout.trim().split('\n').slice(0, 3)) {
    const [a, b] = line.split(',').map(Number); // size, pos
    broken.fill(0, b, b + a);
  }
  await writeFile(at('broken-start.mp4'), broken);
  await browserFile();
  await ffmpeg('-i', at('h264.mp4'), '-c:v', 'copy', '-bsf:v', 'h264_mp4toannexb', '-c:a', 'mp2', '-f', 'mpeg', at('h264.mpg')); // as from surveillance cameras
  for (const name of ['late.wmv', 'late.mpg', 'late.ts', 'h264.mpg']) {
    const [{ data }] = await frames(name, [{}], 0);
    const off = difference(data, await still(at(name), 0));
    assert.ok(off < 4, `${name}: ${off}`);
  }
  const r = await seen('broken-start.mp4', {}, 5, 'browser');
  assert.deepEqual([r.frames, r.thumbnails[0], r.played[0]], [[3, 3, 3, 3, 4], 3, [0, 3]]);
});

for (const by of ['browser', 'ffmpeg']) {
  test(`HDR pictures get the colours of others, by ${by}`, async () => {
    const r = await page.run(async (by) => {
      const media = await load('hlg.webm', by);
      const four = (picture) => {
        const c = new OffscreenCanvas(256, 64).getContext('2d');
        c.drawImage(picture, 0, 0, 256, 64);
        picture.close();
        return [32, 96, 160, 224].map((x) => [...c.getImageData(x, 32, 1, 1).data].slice(0, 3));
      };
      const { decodedBy, file } = await media.export({});
      const frame = four(await media.frame(4e5));
      const made = await engines.browser.open(file);
      const again = [];
      for (let i = 1; i <= 5; i++) {
        const at = performance.now();
        (await media.frame(1e5 * i, { edit: { brightness: i / 100 } })).close();
        again.push(performance.now() - at);
      }
      return { decodedBy, frame, exported: four(await made.frame(4e5)), again: Math.min(...again) };
    }, by);
    assert.equal(r.decodedBy, by);
    // White, grey of 18 %, a red and a blue of 60 and 50 % with 2 % of the others, all with half the light (0.4975) that
    // plain video gives them; without a conversion white is 179.
    const wanted = [[187, 187, 187], [84, 84, 84], [149, 25, 25], [25, 25, 137]];
    for (const what of ['frame', 'exported']) {
      const off = Math.max(...wanted.flat().map((x, i) => Math.abs(x - r[what].flat()[i])));
      assert.ok(off <= 10, `${what}: ${JSON.stringify(r[what])}`);
    }
    assert.ok(r.again < 200, `a frame of another edit takes ${r.again} ms`); // more than a second when each makes the table again
  });
}

test('bright saturated PQ HDR colours stay saturated instead of washing out', async () => {
  const r = await page.run(async () => {
    const media = await load('pq-bright.webm', 'ffmpeg');
    const four = (picture) => {
      const c = new OffscreenCanvas(256, 64).getContext('2d');
      c.drawImage(picture, 0, 0, 256, 64);
      picture.close();
      return [32, 96, 160, 224].map((x) => [...c.getImageData(x, 32, 1, 1).data].slice(0, 3));
    };
    const { decodedBy, file } = await media.export({}, { copy: 'never' });
    const frame = four(await media.frame(2e5));
    const made = await engines.browser.open(file);
    return { decodedBy, frame, exported: four(await made.frame(2e5)) };
  });
  assert.equal(r.decodedBy, 'ffmpeg');
  // 1000 cd/m2 red, yellow, green and magenta: before scaling down out-of-range highlights, washing out lifted the zero channels
  // to 48..151 ([[255,87,87],[252,253,151],[97,255,98],[254,48,253]]). sRGB gamma turns tiny linear differences after YUV/LUT
  // conversion into ~23 on green's R channel while keeping every bar saturated.
  const wanted = [[255, 0, 0], [255, 255, 0], [0, 255, 0], [255, 0, 255]];
  for (const what of ['frame', 'exported']) {
    const off = Math.max(...wanted.flat().map((x, i) => Math.abs(x - r[what].flat()[i])));
    assert.ok(off <= 30, `${what}: ${JSON.stringify(r[what])}`);
  }
});

test('small untagged AV1 uses BT.601 while bitstream-tagged BT.709 AV1 keeps BT.709', async () => {
  const r = await page.run(async () => {
    const measure = async (name) => {
      const media = await load(name, 'browser');
      const matrix = media.info.streams[media.info.video].matrix;
      const { decodedBy, file } = await media.export({}, { copy: 'never' });
      const made = await engines.browser.open(file);
      const pic = await made.frame(2e5);
      const c = new OffscreenCanvas(64, 64).getContext('2d');
      c.drawImage(pic, 0, 0, 64, 64);
      pic.close();
      return { matrix, decodedBy, rgb: [...c.getImageData(32, 32, 1, 1).data].slice(0, 3) };
    };
    return { untagged: await measure('av1-untagged.mp4'), bt709: await measure('av1-bt709.mp4') };
  });
  assert.equal(r.untagged.matrix, 2);
  assert.equal(r.bt709.matrix, 1);
  assert.equal(r.untagged.decodedBy, 'browser');
  assert.equal(r.bt709.decodedBy, 'browser');
  for (const [label, got] of [['untagged', r.untagged.rgb], ['bt709', r.bt709.rgb]]) {
    const off = Math.max(Math.abs(got[0] - 0), Math.abs(got[1] - 200), Math.abs(got[2] - 0));
    assert.ok(off <= 10, `${label}: got ${JSON.stringify(got)}, wanted [0,200,0]`);
  }
});

test('HDR that the browser gives in 8-bit RGB is decoded by FFmpeg', async () => {
  await browserFile();
  const r = await exported('hlg.webm', 'shallow.mp4', {}, {}, { fault: 'shallow' });
  assert.deepEqual([r.decodedBy, r.fellBack], ['ffmpeg', 'decode: HDR in 8-bit RGB']);
  await tallFile();
  const plain = await exported('tall.mp4', 'shallow-plain.mp4', {}, {}, { fault: 'shallow' });
  assert.deepEqual([plain.decodedBy, plain.fellBack], ['browser', null]);
});

test('HDR that only the browser can decode is taken as it gives it', async () => {
  const r = await exported('hlg-av1.mp4', 'shallow-av1.mp4', {}, {}, { fault: 'shallow' });
  assert.deepEqual([r.decodedBy, r.fellBack, r.video.nb_read_frames], ['browser', null, '4']);
  const shown = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('hlg-av1.mp4'));
    for (const who of ['screen', 'player']) engine.fail(who, { fault: 'shallow' });
    let played = 0;
    const width = await media.frame(1e5).then((bitmap) => bitmap.width, (error) => error.reason);
    const how = await media.play({}, { onPicture: (picture) => (picture.close(), played++) }).done.catch((error) => error.reason);
    engine.close();
    return [width, how, played > 0];
  });
  assert.deepEqual(shown, [64, 'ended', true]);
});

test('what is shown and exported has the primaries that the file names, else those of today', async () => {
  for (const [name, primaries, number] of [['red.mp4', 'bt709', 1], ['red-tv.mp4', 'smpte170m', 6]]) {
    const { path, video } = await exported(name, `primaries-${name}`, {});
    const file = await readFile(path); // ffprobe gives those of the headers, which may leave them to the container (colours.test.mjs)
    assert.deepEqual([file.readUInt16BE(file.indexOf('colrnclx') + 8), video.color_space], [number, 'smpte170m'], name);
    const shown = await page.run(async (name) => {
      const media = await load(name, 'browser');
      let seen;
      await media.play({}, { onPicture: (picture) => ((seen ??= picture.colorSpace.toJSON()), picture.close()) }).done;
      return seen;
    }, name);
    assert.deepEqual([shown.primaries, shown.matrix], [primaries, 'smpte170m'], name);
  }
});

test('turned pictures and pixels that are not square', async () => {
  await browserFile();
  const at = (name) => join(dir, name);
  await Promise.all([
    ffmpeg('-display_rotation', '90', '-i', at('h264.mp4'), '-c', 'copy', at('turned.mp4')),
    ffmpeg('-i', at('h264.mp4'), '-c', 'copy', '-aspect', '32:9', '-bsf:v', 'h264_metadata=sample_aspect_ratio=2/1', at('wide.mp4')),
  ]);
  for (const [name, size, filters] of [['turned.mp4', [360, 640], 'null'], ['wide.mp4', [1280, 360], 'scale=1280:360']]) {
    for (const by of ['browser', 'ffmpeg']) {
      const r = await exported(name, `${by}-${name}`, { parts: [{ startUs: 2 * S, endUs: 3 * S }] }, {}, by);
      assert.deepEqual([r.decodedBy, r.video.width, r.video.height, r.video.side_data_list], [by, ...size, undefined]);
      const { stdout } = await ffmpeg('-ss', '2', '-i', at(name), '-vf', `${filters},scale=out_range=pc,format=rgb24`, '-frames:v', '1', '-f', 'rawvideo', '-');
      const off = difference(await still(r.path, 0), stdout, 3);
      assert.ok(off < 6, `${name} by ${by}: the pictures differ by ${off}`);
    }
    const [shown] = await frames(name, [{}], 2 * S);
    assert.deepEqual(shown.size, size);
  }
});

test('a cut in a transport stream, which has no index, decoded by the browser', async () => {
  await browserFile();
  await ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', join(dir, 'stream.ts'));
  const parts = [{ startUs: 3.2 * S, endUs: 4 * S }, { startUs: 1.08 * S, endUs: 2 * S }];
  const [stream, file] = [await exported('stream.ts', 'from-ts.mp4', { parts }), await exported('stream.ts', 'from-ts-ffmpeg.mp4', { parts }, {}, 'ffmpeg')];
  assert.deepEqual([stream.decodedBy, stream.fellBack, stream.video.nb_read_frames], ['browser', null, '43']);
  for (const t of [0, 0.4, 0.8, 1.2]) {
    const off = difference(await still(stream.path, t), await still(file.path, t), 3);
    assert.ok(off < 3, `at ${t} s the pictures differ by ${off}`);
  }
});

test('of the pictures that lead up to a part, an export copies only the one that is shown', async () => {
  await browserFile();
  // Key pictures are 2 s apart. The second part begins between two pictures, the third with one, the last is the end.
  const parts = [{ startUs: 3.21 * S, endUs: 3.6 * S }, { startUs: 1.51 * S, endUs: 1.8 * S }, { startUs: 1.8 * S, endUs: 2 * S }, { startUs: 5.9 * S, endUs: 6 * S }];
  const { copied, frames } = await page.run(async (parts) => {
    const engine = faulty();
    const media = await engine.open(await bytes('h264.mp4'));
    const { file, decodedBy } = await media.export({ parts });
    const { copied } = await engine.counts('exporter');
    const data = await base64(file);
    engine.close();
    return { copied: [decodedBy, copied], frames: data };
  }, parts);
  await writeFile(join(dir, 'led-up.mp4'), Buffer.from(frames, 'base64'));
  const whole = await exported('h264.mp4', 'led-up-ffmpeg.mp4', { parts }, {}, 'ffmpeg');
  // 98 or so are decoded for the 25 that are shown. The decoder gives some behind a part as well.
  assert.ok(copied[0] === 'browser' && copied[1] >= 24 && copied[1] < 45, `${copied}`);
  for (const t of [0, 0.36, 0.4, 0.64, 0.72, 0.88, 0.92]) {
    const off = difference(await still(join(dir, 'led-up.mp4'), t), await still(whole.path, t), 3);
    assert.ok(off < 3, `at ${t} s the pictures differ by ${off}`);
  }
});

test('files that do not say how long they are', async () => {
  const r = await page.run(async () => {
    const out = {};
    for (const name of ['live.mkv', 'large-live.mkv']) {
      const engine = faulty();
      const blob = await bytes(name);
      const media = await engine.open(blob);
      const bitmap = await media.frame(5e6);
      out[name] = { durationUs: media.durationUs, width: bitmap.width, peaks: [...(await media.peaks(6))] };
      engine.close();
    }
    // One that the browser itself makes.
    const c = Object.assign(document.createElement('canvas'), { width: 320, height: 180 });
    const g = c.getContext('2d');
    const recorder = new MediaRecorder(c.captureStream(0), { mimeType: 'video/webm;codecs=vp8' });
    const track = recorder.stream.getVideoTracks()[0];
    const pieces = [];
    recorder.ondataavailable = ({ data }) => pieces.push(data);
    recorder.start(100);
    for (const colour of ['red', 'lime', 'blue']) {
      g.fillStyle = colour;
      g.fillRect(0, 0, 320, 180);
      track.requestFrame();
      await new Promise((resolve) => setTimeout(resolve, 500));
    }
    const stopped = new Promise((resolve) => (recorder.onstop = resolve));
    recorder.stop();
    await stopped;
    const media = await engines.browser.open(new Blob(pieces));
    let played = 0;
    const playback = media.play({}, { onPicture: (picture) => (picture.close(), played++) });
    const done = await media.export({});
    out.recorded = { durationUs: media.durationUs, bytes: done.bytes, width: (await media.frame(media.durationUs)).width, how: await playback.done, played: played > 0 };
    // Whoever does not want to wait for it says so.
    const abort = new AbortController();
    const opening = engines.browser.open(await bytes('live.mkv'), { signal: abort.signal });
    abort.abort();
    out.cancelled = await opening.then(() => 'opened', (error) => error.reason);
    return out;
  });
  for (const name of ['live.mkv', 'large-live.mkv']) {
    assert.ok(Math.abs(r[name].durationUs - 6 * S) < 0.06 * S, `${name}: ${r[name].durationUs}`);
    assert.equal(r[name].width, 640);
    assert.ok(r[name].peaks.every((p) => p > 0.35), `${r[name].peaks}`);
  }
  assert.ok(r.recorded.durationUs > 0.9 * S && r.recorded.durationUs < 5 * S, `${r.recorded.durationUs}`);
  assert.ok(r.recorded.bytes > 0);
  assert.deepEqual([r.recorded.width, r.recorded.how, r.recorded.played, r.cancelled], [320, 'ended', true, 'cancelled']);
  const live = await exported('live.mkv', 'from-live.mp4', {});
  assert.ok(Math.abs(live.seconds - 6) < 0.06 && live.audio, `${live.seconds} s`);
});

/** `name` once more, only up to `share` of it; `out` begins with it. */
async function cutTo(name, share) {
  const all = await readFile(join(dir, name));
  const out = `${Math.round(share * 1e6) / 1e4}-of-${name}`;
  await writeFile(join(dir, out), all.subarray(0, Math.round(all.length * share)));
  return out;
}

/** What an export of `name` came to: its length, or why there is none; and what opening said is missing. */
const tried = (name, by, edit = {}, options = { copy: 'never' }) => page.run(async (name, by, edit, options) => {
  const engine = new Engine({ prefer: by === 'ffmpeg' ? { decode: 'ffmpeg', encode: 'ffmpeg' } : {} });
  try {
    const media = await engine.open(await bytes(name));
    const { missing, durationUs } = media;
    const before = await storedFiles();
    const how = await media.export(edit, options).then(() => ({ reason: 'none' }), ({ reason, atUs, message }) => ({ reason, atUs, message }));
    return { missing, durationUs, ...how, left: how.reason !== 'none' && (await storedFiles()) !== before };
  } catch ({ reason, message }) {
    return { opening: reason, message };
  } finally {
    engine.close();
  }
}, name, by, edit, options);

/** A zoom that is still on its way where the film breaks off. */
const NEAR_ALL = [{ fromUs: 0, untilUs: 6 * S, x: 0.25, y: 0.25, width: 0.5, easeUs: 2 * S }];

test('of a film that breaks off, what is there is the film, if an index tells', async () => {
  const at = (name) => join(dir, name);
  await browserFile();
  await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', '-movflags', '+faststart', at('front.mp4'));
  const { stdout: packets } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts_time,pos,size', '-of', 'csv=p=0', at('front.mp4')]);
  const video = packets.trim().split('\n').map((line) => line.split(',').map(Number));
  for (const share of [0.1, 0.6, 0.99]) {
    const name = await cutTo('front.mp4', share);
    // The packets that are whole, by ffprobe: the film ends with the first one of either stream that is not.
    const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=dts_time,pos,size', '-of', 'csv=p=0', at('front.mp4')]);
    const size = (await readFile(at(name))).length;
    const gone = stdout.trim().split('\n').map((line) => line.split(',').map(Number)).filter(([, bytes, pos]) => pos + bytes > size).map(([dts]) => Math.max(0, dts));
    const ends = Math.min(...gone);
    assert.ok(ends < 5.99, `${ends}`);
    const media = await page.run(async (name) => {
      const { missing, durationUs, times } = await load(name);
      return { missing, durationUs, pictures: times && [...new Float64Array(await times.arrayBuffer())] };
    }, name);
    const whole = video.filter(([, bytes, pos]) => pos + bytes <= size);
    assert.deepEqual(media.pictures, whole.map(([pts]) => Math.round(pts * S)).sort((a, b) => a - b));
    assert.ok(Math.abs(media.durationUs / S - ends) < 0.001 && media.missing.fromUs === media.durationUs, `${share}: ${JSON.stringify(media)}, not ${ends}`);
    assert.ok(Math.abs(media.missing.lengthUs - 6 * S) < 0.05 * S);
    if (ends < 0.1) continue;
    for (const by of ['browser', 'ffmpeg']) for (const zooms of [null, NEAR_ALL]) {
      const r = await exported(name, `whole-${by}.mp4`, { zooms }, {}, by);
      assert.ok(Math.abs(r.seconds - ends) < 0.06 && Math.abs(Number(r.video.nb_read_frames) - ends * 25) <= 1.01, `${share}, ${by}: ${r.seconds} s, ${r.video.nb_read_frames} pictures, not ${ends} s`);
      assert.ok(Math.abs(Number(r.audio.duration) - ends) < 0.06, `${share}, ${by}: ${r.audio.duration} s of sound`);
      if (zooms) continue;
      const last = (Math.floor(ends * 25) - 1) / 25;
      const off = difference(await still(r.path, last), await still(at('front.mp4'), last), 3);
      assert.ok(off < 4, `${share}, ${by}: the last picture is off by ${off}`);
    }
  }
  // Behind all the rest the index is what is missing, or a piece of it. FFmpeg opens one that has the pictures, and not the sound.
  await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', at('behind.mp4'));
  const all = await readFile(at('behind.mp4'));
  const boxes = (from, end) => {
    const found = [];
    for (let i = from; i < end; i += all.readUInt32BE(i)) found.push({ type: all.toString('latin1', i + 4, i + 8), at: i });
    return found;
  };
  const moov = boxes(0, all.length).find(({ type }) => type === 'moov').at;
  const inside = boxes(moov + 8, all.length);
  const [, sound] = inside.filter(({ type }) => type === 'trak');
  const tags = inside.find(({ type }) => type === 'udta');
  const opened = async (size) => tried(await cutTo('behind.mp4', size / all.length), 'browser');
  for (const size of [0.1 * all.length, 0.6 * all.length, moov, moov + 60, sound.at, sound.at + 60, sound.at + 600]) {
    const r = await opened(size);
    assert.equal(r.opening, 'incomplete', `${size} of ${all.length}: ${JSON.stringify(r)}`);
  }
  const untagged = await opened(tags.at + 20); // nothing of the film is missing
  assert.deepEqual([untagged.missing, untagged.reason], [null, 'none'], JSON.stringify(untagged));
});

test('an export says from when on a film is missing that breaks off where no index tells', async () => {
  const at = (name) => join(dir, name);
  await browserFile();
  await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', at('film.mkv'));
  await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', '-movflags', 'frag_keyframe+empty_moov', at('fragments.mp4'));
  await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', at('film.ts'));
  for (const name of ['film.mkv', 'fragments.mp4']) {
    for (const by of ['browser', 'ffmpeg']) {
      const whole = await tried(name, by);
      assert.deepEqual([whole.missing, whole.reason], [null, 'none'], `${name}, ${by}: ${whole.message}`);
    }
    for (const share of [0.1, 0.6, 0.99]) {
      const part = await cutTo(name, share);
      const { stdout } = await run('ffprobe', ['-v', 'quiet', '-show_entries', 'packet=pts_time,duration_time,stream_index', '-of', 'csv=p=0', at(part)]).catch((error) => error);
      const until = [0, 0];
      for (const line of stdout.trim().split('\n').filter(Boolean)) {
        const [stream, pts, duration] = line.split(',').map(Number);
        if (pts + duration > until[stream]) until[stream] = pts + duration;
      }
      const ends = Math.min(...until);
      for (const by of ['browser', 'ffmpeg']) {
        const r = await tried(part, by);
        if (name === 'fragments.mp4') { // as FFmpeg writes them they do not say how long all is
          if (ends === 0) { // the first fragment is not whole, and has its sound behind its pictures
            assert.equal(r.opening, 'incomplete', `${part}: ${JSON.stringify(r)}`);
            continue;
          }
          assert.deepEqual([r.reason, r.missing, Math.abs(r.durationUs / S - ends) < 0.05], ['none', { fromUs: r.durationUs, lengthUs: null }, true], `${part}: ${JSON.stringify(r)}, not ${until}`);
          continue;
        }
        assert.ok(r.missing && r.missing.fromUs === null, `${part}: ${JSON.stringify(r)}`);
        if (Math.max(...until) > 5.85) continue; // next to nothing is lost
        assert.deepEqual([r.reason, r.left], ['incomplete', false], `${part}, ${by}: ${JSON.stringify(r)}`);
        assert.ok(Math.abs(r.atUs / S - ends) < 0.15 && r.message.includes(' s into it'), `${part}, ${by}: ${r.atUs} (${r.message}), not ${ends}`);
        const near = await tried(part, by, { zooms: NEAR_ALL });
        assert.deepEqual([near.reason, near.atUs, near.left], ['incomplete', r.atUs, false], `${part}, ${by}, zoomed: ${JSON.stringify(near)}`);
        // What lies before that is as good as ever.
        if (ends > 1) assert.equal((await tried(part, by, { parts: [{ startUs: 0, endUs: r.atUs }] })).reason, 'none');
      }
    }
  }
  // A transport stream never says how long it is: the film is as long as what is there.
  for (const share of [0.1, 0.6, 0.99]) {
    const part = await cutTo('film.ts', share);
    const r = await tried(part, 'browser');
    assert.ok(r.missing === null && r.reason === 'none' && r.durationUs < (share + 0.15) * 6 * S, `${part}: ${JSON.stringify(r)}`);
  }
});

/** Rows of ffprobe: `stream_index,dts_time,duration_time,size,pos`. What only leads in to the sound has no duration. */
const packetsOf = (rows) => rows.trim().split('\n').map((row) => row.split(',').map((v) => Number(v) || 0))
  .map(([stream, dts, duration, bytes, pos]) => ({ stream, dts, bytes, pos, ends: dts + duration }));

test('the copy of a film that breaks off has no packet of which only a part is there', async () => {
  const at = (name) => join(dir, name);
  await browserFile();
  for (const [name, flags] of [['front.mp4', '+faststart'], ['fragments.mp4', 'frag_keyframe+empty_moov']]) {
    await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', '-movflags', flags, at(name));
    const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=stream_index,dts_time,duration_time,pos,size', '-of', 'csv=p=0', at(name)]);
    const packets = packetsOf(stdout);
    const all = await readFile(at(name));
    // In the middle of a picture and in that of a piece of sound.
    for (const stream of [0, 1]) {
      const cut = packets.find((p) => p.stream === stream && p.dts >= 3.5);
      const size = cut.pos + Math.floor(cut.bytes / 2);
      const part = `half-${stream}-${name}`;
      await writeFile(at(part), all.subarray(0, size));
      const r = await exported(part, `copy-${part}`, {}, { copy: 'auto', videoBitRate: 1e9 }); // which asks FFmpeg whether all of it can be decoded
      assert.ok(r.copied, `${part}: ${JSON.stringify(r)}`);
      // As far as there are pictures and sound (in a fragment the sound may come behind all pictures), or on to the next key
      // picture, where a copy may end.
      const there = packets.filter((p) => p.pos + p.bytes <= size);
      const heard = Math.max(...there.filter((p) => p.stream === 1).map((p) => p.ends));
      const pictures = there.filter((p) => p.stream === 0);
      const [least, most] = [pictures.filter((p) => p.dts < heard).length, pictures.length];
      const made = Number(r.video.nb_read_frames);
      assert.ok(made >= least && made <= most, `${part}: ${made} pictures, not ${least} to ${most}`);
    }
  }
});

test('a film in fragments that breaks off between two of them is told by the list at its beginning', async () => {
  const at = (name) => join(dir, name);
  await browserFile();
  await ffmpeg('-i', at('h264.mp4'), '-c', 'copy', '-movflags', 'dash+global_sidx', '-frag_duration', '1000000', at('listed.mp4'));
  const all = await readFile(at('listed.mp4'));
  const fragments = [];
  for (let i = 0; i + 8 <= all.length; i += all.readUInt32BE(i)) if (all.toString('latin1', i + 4, i + 8) === 'moof') fragments.push(i);
  assert.ok(fragments.length > 5, `${fragments}`);
  assert.deepEqual([(await tried('listed.mp4', 'browser')).missing, (await tried('listed.mp4', 'browser')).reason], [null, 'none']);
  const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=stream_index,dts_time,duration_time,pos,size', '-of', 'csv=p=0', at('listed.mp4')]);
  const packets = packetsOf(stdout);
  const film = await exported('listed.mp4', 'of-listed.mp4', {}, { copy: 'never' });
  // Between two of them, and in what one begins with: FFmpeg only sees those before.
  for (const size of [fragments[2], fragments[3], fragments.at(-2), fragments.at(-1), fragments[4] + 60]) {
    const part = await cutTo('listed.mp4', size / all.length);
    const there = packets.filter((p) => p.pos + p.bytes <= size);
    const ends = Math.min(...[0, 1].map((stream) => Math.max(0, ...there.filter((p) => p.stream === stream).map((p) => p.ends))));
    for (const options of [{ copy: 'never' }, { copy: 'auto', videoBitRate: 1e9 }]) {
      const r = await tried(part, 'browser', {}, options);
      assert.ok(r.missing?.lengthUs === null && r.missing.fromUs === r.durationUs && Math.abs(r.durationUs / S - ends) < 0.05, `${size}: ${JSON.stringify(r)}, not ${ends}`);
      assert.equal(r.reason, 'none', `${size}: ${JSON.stringify(r)}`);
    }
    const made = await exported(part, `of-${part}`, {}, { copy: 'never' });
    assert.ok(Math.abs(made.seconds - ends) < 0.06, `${size}: ${made.seconds} s, not ${ends}`);
    const last = (Math.floor(ends * 25) - 1) / 25;
    const off = difference(await still(made.path, last), await still(film.path, last), 3);
    assert.ok(off < 4, `${size}: the last picture is off by ${off}`);
  }
  // In the head of the first one, with no picture and no sound yet.
  const r = await tried(await cutTo('listed.mp4', (fragments[0] + 60) / all.length), 'browser');
  assert.equal(r.opening, 'incomplete', JSON.stringify(r));
});

test('a film of thousands of fragments opens as fast as without the look at its end', async () => {
  const at = (name) => join(dir, name);
  await ffmpeg('-f', 'lavfi', '-i', 'color=c=gray:s=64x36:r=5:d=7200', '-c:v', 'mpeg4', '-g', '5', '-movflags', 'frag_keyframe+empty_moov+default_base_moof', at('thousands.mp4'));
  const all = await readFile(at('thousands.mp4'));
  await writeFile(at('thousands-cut.mp4'), all.subarray(0, all.length - 1000));
  const r = await page.run(async () => {
    const { isCutShort } = await import('/src/whole.js');
    const out = {};
    for (const name of ['thousands.mp4', 'thousands-cut.mp4']) {
      const file = await bytes(name);
      const [opening, looking] = [[], []];
      for (let i = 0; i < 5; i++) {
        const engine = new Engine();
        await engine.load();
        let t = performance.now();
        const media = await engine.open(file);
        opening.push(performance.now() - t);
        out[name] = { missing: media.missing !== null };
        engine.close();
        t = performance.now();
        await isCutShort(file, 'mov,mp4');
        looking.push(performance.now() - t);
      }
      const middle = (a) => a.sort((x, y) => x - y)[2];
      Object.assign(out[name], { opening: middle(opening), looking: middle(looking) });
    }
    return out;
  });
  assert.deepEqual([r['thousands.mp4'].missing, r['thousands-cut.mp4'].missing], [false, true]);
  // Without the look opening takes the rest of that time. Going through all of them took 20 to 100 times as long.
  for (const { opening, looking } of Object.values(r)) assert.ok(looking < 0.5 * (opening - looking), JSON.stringify(r));
});

test('an export says that a sound under the video breaks off, and joined files lack nothing', async () => {
  await browserFile();
  await ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', join(dir, 'film.mkv'));
  const part = await cutTo('film.mkv', 0.6);
  const r = await page.run(async (name) => {
    const [video, sound] = [await load('h264.mp4'), await load(name)];
    const how = (options) => video.export({}, { sounds: [{ media: sound, ...options }] }).then(() => ['none'], ({ reason, sound, file, atUs }) => [reason, sound, file ?? null, atUs]);
    const reel = engines.browser.join({ 1: video });
    const out = { all: await how({}), begin: await how({ endUs: 2e6 }), played: await video.play({ parts: [{ startUs: 0, endUs: 0.5e6 }] }, { sounds: [{ media: sound, startUs: 5e6 }], onPicture: (picture) => picture.close() }).done, joined: reel.missing };
    reel.close();
    await video.close();
    await sound.close();
    return out;
  }, part);
  assert.deepEqual(r.all.slice(0, 3), ['incomplete', 0, null], JSON.stringify(r));
  assert.ok(r.all[3] > 2 * S && r.all[3] < 5 * S, JSON.stringify(r));
  assert.deepEqual([r.begin, r.played, r.joined], [['none'], 'ended', null]);
});

test('a film that is damaged in its middle does not count as one that breaks off', async () => {
  await browserFile();
  await ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', '-movflags', '+faststart', join(dir, 'front.mp4'));
  await ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', join(dir, 'film.mkv'));
  for (const name of ['front.mp4', 'film.mkv']) {
    const all = await readFile(join(dir, name));
    all.fill(0x55, Math.round(all.length * 0.5), Math.round(all.length * 0.55));
    await writeFile(join(dir, `damaged-${name}`), all);
    const r = await tried(`damaged-${name}`, 'browser');
    assert.deepEqual([r.missing, r.reason], [null, 'none'], JSON.stringify(r));
    assert.ok(Math.abs(r.durationUs - 6 * S) < 0.05 * S);
  }
});

test('a sound that nothing can decode does not stop the picture', async () => {
  const r = await exported('odd-sound.mkv', 'without-sound.mp4', { parts: [{ startUs: S, endUs: 2 * S }] });
  assert.deepEqual([r.video.nb_read_frames, r.audio], ['25', undefined]);
  const [how, decodable] = await page.run(async () => {
    const media = await load('odd-sound.mkv');
    return [await media.play({ parts: [{ startUs: 0, endUs: 2e5 }] }).done, media.audio.decodable];
  });
  assert.deepEqual([how, decodable], ['ended', false]);
});

test('an export of a file without any good picture says so and leaves nothing', async () => {
  await browserFile();
  const r = await page.run(async () => {
    const good = new Uint8Array(await (await bytes('h264.mp4')).arrayBuffer());
    const view = new DataView(good.buffer);
    for (let at = 0; at < good.length; at += view.getUint32(at)) {
      if (String.fromCharCode(...good.subarray(at + 4, at + 8)) === 'mdat') good.fill(0, at + 8, at + view.getUint32(at));
    }
    const files = async () => {
      return (await storedNames()).length;
    };
    const why = (work) => work.then(() => 'none', (error) => error.reason);
    const before = await files();
    const out = [];
    for (const by of ['browser', 'ffmpeg']) {
      const media = await engines[by].open(new Blob([good]));
      out.push(await why(media.export({})), await why(media.frame(1e6)), (await files()) - before);
    }
    return out;
  });
  assert.deepEqual(r, ['no-picture', 'no-picture', 0, 'no-picture', 'no-picture', 0]);
});

test('an encoder of the browser that fails tries other H.264 configs before falling back to FFmpeg', async () => {
  for (const after of [0, 20]) {
    // One-shot failure on the first H.264 config, which a small picture was tried with before, retries with the next one via nextEncoder().
    const retried = await exported('mpeg4.mp4', `encoder-retry-${after}.mp4`, { parts: [{ startUs: 0, endUs: 2 * S }] }, {}, { fault: 'encoder', after, of: 2 });
    assert.deepEqual([retried.encodedBy, retried.video.codec_name, retried.video.nb_read_frames, typeof retried.fellBack], ['browser', 'h264', '50', 'string']);
    // Persistent failure exhausts all H.264 configs and falls back to FFmpeg.
    const replaced = await exported('mpeg4.mp4', `encoder-${after}.mp4`, { parts: [{ startUs: 0, endUs: 2 * S }] }, {}, { fault: 'encoder', after, always: true });
    assert.deepEqual([replaced.encodedBy, replaced.video.nb_read_frames, typeof replaced.fellBack], ['ffmpeg', '50', 'string']);
  }
});

test('a decoder failing in one file does not leave another without its only decoder', async () => {
  await browserFile();
  const result = await page.run(async () => {
    const engine = faulty();
    try {
      const first = await engine.open(await bytes('h264.mp4'));
      const last = await engine.open(await bytes('av1-bt709.mp4'));
      const reel = engine.join({ 7: first, 0: last });
      engine.fail('player', { fault: 'dies', after: 3, of: 1 });
      const parts = [{ file: 7, startUs: 0, endUs: 800_000 }, { file: 0, startUs: 0, endUs: last.durationUs }];
      const at = [];
      const how = await reel.play({ parts }, { onPicture: (picture, us) => (picture.close(), at.push(us)) }).done;
      return { how, at };
    } finally {
      engine.close();
    }
  });
  assert.equal(result.how, 'ended');
  assert.ok(result.at.at(-1) >= 800_000, result.at.join(', '));
  assert.ok(result.at.every((us, i) => !i || result.at[i - 1] < us));
});

test('a decoder of the browser that fails on the way is replaced', async () => {
  await browserFile();
  const r = await exported('h264.mp4', 'decoder-died.mp4', { parts: [{ startUs: 0, endUs: 3 * S }] }, {}, { fault: 'dies', after: 20 });
  assert.deepEqual([r.decodedBy, r.encodedBy, r.video.nb_read_frames, typeof r.fellBack], ['ffmpeg', 'browser', '75', 'string']);
  const played = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('h264.mp4'));
    engine.fail('player', { fault: 'dies', after: 40 });
    engine.fail('screen', { fault: 'dies', after: 3 });
    const at = [];
    const playback = media.play({ parts: [{ startUs: 0, endUs: 3e6 }] }, { onPicture: (picture, us) => (picture.close(), at.push(us)) });
    const how = await playback.done;
    const { width } = await media.frame(1.9e6);
    const counts = await engine.counts('player');
    engine.close();
    return { how, at, width, decoded: counts.decoded };
  });
  assert.deepEqual([played.how, played.width, played.decoded >= 40], ['ended', 640, true]);
  assert.ok(played.at.every((us, i) => us % 40000 === 0 && (i === 0 || us > played.at[i - 1])), `${played.at}`);
  assert.ok(played.at.at(-1) > 2.5 * S, `${played.at}`);
});

test('an export whose pictures the graphics card lost at its very end is made again', async () => {
  await browserFile();
  const edit = { parts: [{ startUs: 0, endUs: 3 * S }] };
  const lost = await exported('h264.mp4', 'card-lost.mp4', edit, {}, { fault: 'lost', after: 70 });
  assert.deepEqual([lost.decodedBy, lost.encodedBy, lost.video.nb_read_frames, typeof lost.fellBack], ['ffmpeg', 'browser', '75', 'string']);
  const well = await exported('h264.mp4', 'card-kept.mp4', edit);
  assert.deepEqual([well.decodedBy, well.fellBack ?? null], ['browser', null]);
});

test('what was decoded before a part began is not decoded again, unless the part begins elsewhere', async () => {
  assert.deepEqual(await page.run(async () => {
    const { Pump } = await import('/src/transcode.js');
    return [[0, 40, 20, 60], [1000, 1040, 1020]].map((times) => {
      let restarts = 0;
      let closed = 0;
      const picture = () => ({ close: () => { closed++; } });
      const pump = new Pump(null, null, { inputs: [], fps: 30, parts: [] });
      Object.assign(pump, { known: [0, 40, 20], pictures: [picture(), picture()], dec: { restart: () => { restarts++; } } });
      return [times.map((ptsUs) => pump.isKnown({ ptsUs })), restarts, closed, pump.pictures.length];
    });
  }), [[[true, true, true, false], 0, 0, 2], [[false, false, false], 1, 2, 0]]);
});

test('a single HDR picture without a format is read by a canvas, as in an export', async () => {
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('hlg.webm'));
    const looks = async () => {
      const picture = await media.frame(0);
      const c = new OffscreenCanvas(picture.width, picture.height).getContext('2d');
      c.drawImage(picture, 0, 0);
      return [0.125, 0.375, 0.625, 0.875].flatMap((x) => [...c.getImageData(picture.width * x, picture.height / 2, 1, 1).data]);
    };
    engine.fail('screen', { fault: 'surface' });
    const read = await looks();
    const { copied, decoded } = await engine.counts('screen');
    engine.close();
    return { read, copied, decoded };
  });
  assert.equal(r.copied, 0);
  assert.ok(r.decoded > 0);
  assert.ok(r.read[0] > 150 && Math.abs(r.read[0] - r.read[2]) < 6, `${r.read}`); // white
  assert.ok(r.read[8] > 2 * r.read[9] && r.read[14] > 2 * r.read[12], `${r.read}`); // red, blue
});

test('the sound goes on where the pictures take too long, and those that come are not late for ever', async () => {
  await browserFile();
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('h264.mp4'));
    engine.fail('player', { fault: 'slow', ms: 120 }); // three times what there is for one
    const states = [];
    const late = [];
    const playback = media.play({ parts: [{ startUs: 0, endUs: 4e6 }] }, {
      onState: (state) => states.push(state),
      onPicture: (picture, us) => (picture.close(), late.push(Math.round((playback?.positionUs ?? 0) - us) / 1000)),
    });
    await playback.done;
    engine.close();
    return { states, late };
  });
  assert.deepEqual(r.states, ['playing', 'ended']);
  assert.ok(r.late.length >= 8, `${r.late}`);
  assert.ok(r.late.every((ms) => ms < 900), `${r.late}`);
});

for (const compact of [false, true]) test(`a decoder slower than the video is waited for only where no key picture lets it go on${compact ? ' with room for four pictures' : ''}`, async () => {
  await browserFile();
  const { path } = await exported('mpeg4.mp4', 'onekey.mp4', {}, {}, { fault: 'onekey' });
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v', '-show_entries', 'packet=flags', '-of', 'csv=p=0', path]);
  assert.equal(stdout.match(/K/g).length, 1);
  const [often, once] = await page.run((compact) => Promise.all(['h264.mp4', 'onekey.mp4'].map(async (name) => {
    const engine = faulty();
    engine.compact = compact;
    const media = await engine.open(await bytes(name));
    engine.fail('player', { fault: 'slowly', ms: 70 }); // 40 are between two
    const [states, late, at] = [[], [], []];
    const playback = media.play({ parts: [{ startUs: 0, endUs: 5e6 }] }, {
      onState: (state) => states.push(state),
      onPicture: (picture, us) => (picture.close(), at.push(us), late.push(Math.round((playback?.positionUs ?? 0) - us) / 1000)),
    });
    await playback.done;
    engine.close();
    return { states, late, last: at.at(-1) };
  })), compact);
  assert.deepEqual(often.states, ['playing', 'ended']);
  assert.ok(once.states.length > 3 && once.states.every((state, i) => state === (i === once.states.length - 1 ? 'ended' : i % 2 ? 'waiting' : 'playing')), `${once.states}`);
  assert.ok(once.late.every((ms) => ms < 1500), `${once.late}`);
  assert.deepEqual([often.last, once.last], [4.96 * S, 4.96 * S]);
});

test('a part that begins long after its key picture does not stop the sound', async () => {
  await browserFile();
  await exported('mpeg4.mp4', 'onekey.mp4', {}, {}, { fault: 'onekey' });
  const states = await page.run(async () => {
    const engine = new Engine();
    const media = await engine.open(await bytes('onekey.mp4'));
    const all = [];
    const parts = [[0.5, 1.5], [3.8, 4.8], [2.5, 3.5], [4, 5]].map(([from, to]) => ({ startUs: from * 1e6, endUs: to * 1e6 }));
    await media.play({ parts }, { onState: (state) => all.push(state), onPicture: (picture) => picture.close() }).done;
    engine.close();
    return all;
  });
  assert.deepEqual(states, ['playing', 'ended']);
});

test('skipping pre-roll under load never shows a cut-away picture during playback', async () => {
  const raw = join(dir, 'opengop-v.mp4');
  const clip = join(dir, 'opengop-cut.mp4');
  const heldClip = join(dir, 'held-cut.mp4');
  const triClip = join(dir, 'tricolor-cut.mp4');
  await writeFile(raw, gunzipSync(Buffer.from(OPEN_GOP_CUT.join(''), 'base64')));
  await Promise.all([
    ffmpeg('-i', raw, '-f', 'lavfi', '-i', 'aevalsrc=0.35*sin(2*PI*t*440):s=48000:d=9', '-map', '0:v', '-map', '1:a', '-c:v', 'copy', '-c:a', 'aac', '-b:a', '96k', '-shortest', clip),
    // Screen-recording style: one blue frame at 0 s held for 3 s, then one green frame at 3 s held for 3 s.
    ffmpeg(
      '-f', 'lavfi', '-i', 'color=blue:s=64x36:r=1:d=3',
      '-f', 'lavfi', '-i', 'color=lime:s=64x36:r=1:d=3',
      '-f', 'lavfi', '-i', 'aevalsrc=0.35*sin(2*PI*t*440):s=48000:d=6',
      '-filter_complex', '[0:v][1:v]concat=n=2:v=1:a=0,settb=1/1000,select=eq(n\\,0)+eq(n\\,3)[v]',
      '-map', '[v]', '-map', '2:a', '-fps_mode', 'passthrough', '-enc_time_base', '1/1000',
      '-c:v', 'mpeg4', '-q:v', '2', '-g', '1', '-c:a', 'aac', '-b:a', '96k', '-shortest', heldClip,
    ),
    // Distinct part-0 (blue) vs part-1 (green) vs cut-away pre-roll (magenta) with B-frames, to prove part 1 shows its own frames at exact cut boundaries.
    ffmpeg(
      '-f', 'lavfi', '-i', 'color=magenta:s=64x36:r=25:d=3',
      '-f', 'lavfi', '-i', 'color=lime:s=64x36:r=25:d=2',
      '-f', 'lavfi', '-i', 'color=blue:s=64x36:r=25:d=2',
      '-f', 'lavfi', '-i', 'aevalsrc=0.35*sin(2*PI*t*440):s=48000:d=7',
      '-filter_complex', '[0:v][1:v][2:v]concat=n=3:v=1:a=0[v]',
      '-map', '[v]', '-map', '3:a', '-c:v', 'mpeg4', '-q:v', '2', '-g', '50', '-bf', '2',
      '-c:a', 'aac', '-b:a', '96k', '-shortest', triClip,
    ),
  ]);
  await exported('opengop-cut.mp4', 'closedgop-cut.mp4', {});
  const plainEdit = {
    parts: [
      { startUs: 4 * S, endUs: 6 * S, speed: 4 },
      { startUs: 3 * S, endUs: 5 * S, speed: 4 },
    ],
  };
  const dissolveEdit = {
    parts: [
      { startUs: 4 * S, endUs: 6 * S, speed: 4 },
      { startUs: 3 * S, endUs: 5 * S, speed: 4, enter: { kind: 'dissolve', lengthUs: 0.2 * S } },
    ],
  };
  const heldEdit = {
    parts: [
      { startUs: 3.5 * S, endUs: 4.5 * S, speed: 2 },
      { startUs: 1.0 * S, endUs: 2.5 * S, speed: 2 },
    ],
  };
  const exactCutEdit = {
    parts: [
      { startUs: 5 * S, endUs: 6 * S, speed: 4 },
      { startUs: 3 * S, endUs: 3.24 * S, speed: 2 },
    ],
  };
  const res = await page.run(async (plainEdit, dissolveEdit, heldEdit, exactCutEdit) => {
    const blob = await bytes('opengop-cut.mp4');
    const closedBlob = await bytes('closedgop-cut.mp4');
    const heldBlob = await bytes('held-cut.mp4');
    const triBlob = await bytes('tricolor-cut.mp4');
    const sampleColor = (picture) => {
      const c = new OffscreenCanvas(1, 1).getContext('2d', { willReadFrequently: true });
      c.drawImage(picture, 0, 0, 1, 1);
      const [r, g, b] = c.getImageData(0, 0, 1, 1).data;
      picture.close();
      return {
        r, g, b,
        bad: r > 120 && b > 120 && r - g > 60,
        green: g > 120 && g - r > 50 && g - b > 50,
        blue: b > 120 && b - r > 50 && b - g > 50,
      };
    };
    const runPlay = async (srcBlob, prefer, fault, edit, fromUs = 0) => {
      const engine = faulty(prefer);
      const media = await engine.open(srcBlob);
      if (fault) engine.fail('player', fault);
      const shown = [];
      await media.play(edit, { fromUs, onPicture: (picture, us) => shown.push({ us, ...sampleColor(picture) }) }).done;
      engine.close();
      return {
        total: shown.length,
        bad: shown.filter((x) => x.bad),
        green: shown.filter((x) => x.green).length,
        blue: shown.filter((x) => x.blue).length,
      };
    };
    const results = {};
    // FFmpeg software decode skipping pre-roll under load: plain cut and dissolve transition on open-GOP H.264.
    results.ffmpegPlain = await runPlay(blob, { decode: 'ffmpeg', draw: 'ffmpeg' }, { fault: 'slow-step', ms: 20, fromPart: 1, count: 40 }, plainEdit);
    results.ffmpegDissolve = await runPlay(blob, { decode: 'ffmpeg', draw: 'ffmpeg' }, { fault: 'slow-step', ms: 20, fromPart: 1, count: 40 }, dissolveEdit);
    // Browser VideoDecoder skipping pre-roll under load on closed-GOP H.264 (same magenta/green split).
    results.browserFilters = await runPlay(closedBlob, { draw: 'ffmpeg' }, { fault: 'slowly', ms: 30 }, plainEdit);
    results.browserDefault = await runPlay(closedBlob, {}, { fault: 'slowly', ms: 30 }, plainEdit);
    // Long-held frame (screen-recording style) whose only picture started before the cut must still show when skip arrives near part end.
    results.heldEndSkip = await runPlay(heldBlob, { decode: 'ffmpeg', draw: 'ffmpeg' }, { fault: 'slow-step', ms: 40, fromPart: 1, count: 20 }, heldEdit);
    // Cut landing right on a picture (within CUT_NEAR_US of fromUs) must still show part 1's own green picture and zero cut-away magenta.
    results.exactCutFrame = await runPlay(triBlob, { decode: 'ffmpeg', draw: 'ffmpeg' }, { fault: 'slow-step', ms: 20, fromPart: 1, count: 40 }, exactCutEdit);
    // Seek mid-cut, single frame(), export, and GIF must also show zero cut-away pixels.
    results.seekPlay = await runPlay(blob, { decode: 'ffmpeg', draw: 'ffmpeg' }, null, plainEdit, 500_000);
    const engine = new Engine({ prefer: { decode: 'ffmpeg', draw: 'ffmpeg' } });
    const media = await engine.open(blob);
    results.frameAtCut = sampleColor(await media.frame(500_000, { edit: plainEdit }));
    const mp4 = await media.export(dissolveEdit, { copy: 'never', videoBitRate: 1e6 });
    const mp4Data = await base64(mp4.file);
    const gif = await media.export(dissolveEdit, { format: 'gif', longSide: 64, fps: 12, copy: undefined });
    const gifData = await base64(gif.file);
    await media.close();
    engine.close();
    return { ...results, mp4: mp4Data, gif: gifData };
  }, plainEdit, dissolveEdit, heldEdit, exactCutEdit);

  for (const key of ['ffmpegPlain', 'ffmpegDissolve', 'browserFilters', 'browserDefault', 'seekPlay']) {
    assert.ok(res[key].total >= 3, `${key}: too few frames (${res[key].total})`);
    assert.deepEqual(res[key].bad, [], `${key}: cut-away magenta frames leaked: ${JSON.stringify(res[key].bad.slice(0, 5))}`);
  }
  assert.ok(res.heldEndSkip.blue >= 1, `heldEndSkip: part 1 long-held blue frame was dropped (${JSON.stringify(res.heldEndSkip)})`);
  assert.deepEqual(res.heldEndSkip.bad, [], `heldEndSkip: unexpected magenta: ${JSON.stringify(res.heldEndSkip.bad.slice(0, 5))}`);
  assert.ok(res.exactCutFrame.blue >= 1 && res.exactCutFrame.green >= 1, `exactCutFrame: part 1 green frame at exact cut was dropped (${JSON.stringify(res.exactCutFrame)})`);
  assert.deepEqual(res.exactCutFrame.bad, [], `exactCutFrame: cut-away magenta frames leaked: ${JSON.stringify(res.exactCutFrame.bad.slice(0, 5))}`);
  assert.equal(res.frameAtCut.bad, false, `frameAtCut leaked magenta: ${JSON.stringify(res.frameAtCut)}`);

  // Verify every frame in exported MP4 and GIF is green (zero magenta).
  for (const [label, b64] of [['mp4', res.mp4], ['gif', res.gif]]) {
    const out = join(dir, `opengop-out.${label}`);
    await writeFile(out, Buffer.from(b64, 'base64'));
    const { stdout } = await ffmpeg('-i', out, '-an', '-fps_mode', 'passthrough', '-vf', 'crop=2:2:31:17', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-');
    assert.ok(stdout.length >= 12 * 10, `${label}: too few frames`);
    for (let i = 0; i < stdout.length; i += 12) {
      const [r, g, b] = [stdout[i], stdout[i + 1], stdout[i + 2]];
      assert.ok(!(r > 120 && b > 120 && r - g > 60), `${label} frame ${i / 12} leaked magenta rgb=(${r},${g},${b})`);
    }
  }
});

test('pictures that are shown for long all come in time, though the decoder keeps some to itself', async () => {
  await browserFile();
  const late = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('h264.mp4'));
    engine.fail('player', { fault: 'reserved', most: 3 });
    const late = [];
    const playback = media.play({ parts: [{ startUs: 0, endUs: 1.6e6, speed: 0.25 }] }, {
      onPicture: (picture, us) => (picture.close(), late.push(Math.round((playback?.positionUs ?? 0) - us) / 1000)),
    });
    await playback.done;
    engine.close();
    return late;
  });
  assert.ok(late.length >= 38, `${late.length}`);
  assert.ok(late.every((ms) => ms < 500), `${late}`);
});

test('a decoder that has only a few pictures does not stop where the sound lies behind them in the file', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=120:d=2.5', ...SOURCE.slice(4), '-t', '2.5', '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'aac', join(dir, 'quick-mpeg4.mp4'));
  await exported('quick-mpeg4.mp4', 'quick.mp4', {});
  // Written as if the sound began later, then without the word on that: each sound lies almost 1 s behind its pictures.
  await ffmpeg('-i', join(dir, 'quick.mp4'), '-itsoffset', '0.97', '-i', join(dir, 'quick.mp4'), '-map', '0:v', '-map', '1:a', '-c', 'copy', join(dir, 'later.mp4'));
  const behind = await readFile(join(dir, 'later.mp4'));
  behind.write('free', behind.lastIndexOf('edts'));
  await writeFile(join(dir, 'behind.mp4'), behind);
  for (const most of [4, 8]) {
    const r = await runWithCard(async (most) => {
      const engine = faulty({ draw: 'card' });
      const media = await engine.open(await bytes('behind.mp4'));
      engine.fail('player', { fault: 'few', most });
      let pictures = 0;
      const playback = media.play({}, { onPicture: (picture) => (picture.close(), pictures++) });
      const how = await Promise.race([playback.done, new Promise((resolve) => setTimeout(resolve, 20000, 'stopped'))]);
      const { copied } = await engine.counts('player');
      engine.close();
      return { how, pictures, copied };
    }, most);
    assert.ok(r.how === 'ended' && r.pictures > 20 && r.copied === 0, `with ${most}: ${JSON.stringify(r)}`);
  }
});

test('pictures that are seconds apart come in time, though the decoder gives one only once it has later ones', async () => {
  const all = await page.run(() => Promise.all(['browser', 'ffmpeg'].map(async (by) => {
    const media = await load('apart.mp4', by);
    const c = new OffscreenCanvas(1, 1).getContext('2d', { willReadFrequently: true });
    const [seen, states] = [[], []];
    let light = -99;
    const playback = media.play({ parts: [{ startUs: 0, endUs: 39.6e6, speed: 2 }] }, {
      onState: (state) => states.push(state),
      onPicture: (picture, us) => {
        c.drawImage(picture, 0, 0, 1, 1);
        picture.close();
        const now = c.getImageData(0, 0, 1, 1).data[0];
        if (Math.abs(now - light) > 6) seen.push((playback?.positionUs ?? 0) / 1e6);
        light = now;
      },
    });
    await playback.done;
    media.close();
    return { by, seen, states };
  })));
  for (const { by, seen, states } of all) {
    assert.equal(seen.length, 18, `${by}: ${seen}`);
    assert.ok(seen.every((at, i) => at >= i * 1.1 - 0.05 && at < i * 1.1 + 0.4), `${by}: ${seen}`); // half a second is what it was late by
    assert.deepEqual(states, ['playing', 'ended'], by);
  }
});

test('a decoder starts over only with a key picture that nothing behind refers past', async () => {
  await browserFile();
  const [whole, open] = await withFfmpeg('h264.mp4', async (ff, blob, config) => {
    const file = new Uint8Array(await blob.arrayBuffer());
    const keys = () => {
      const job = ff.openJob(new Blob([file]), null, { ...config, parts: [{ startUs: 0, endUs: 1e7, speed: 1 }], decodeOutside: true });
      const out = [];
      for (let step; (step = job.step()) !== 0; ) if (step === 2) out.push(job.packet());
      job.close();
      return out.filter(({ key }) => key);
    };
    const before = keys();
    // The second one becomes a plain I picture, as in an open GOP: its slices are 1 instead of 5.
    const { data } = before[1];
    const at = file.findIndex((_, i) => data.subarray(0, 64).every((x, k) => x === file[i + k]));
    for (let i = 0; i < data.length; i += 4 + new DataView(data.buffer, data.byteOffset + i).getUint32(0)) if ((data[i + 4] & 31) === 5) file[at + i + 4] -= 4;
    return [before, keys()].map((all) => all.map(({ clean }) => clean));
  });
  assert.ok(whole.length > 1 && whole.every((clean) => clean), `${whole}`);
  assert.deepEqual(open, whole.map((_, i) => i !== 1));
});

test('an AVI cut shows the same pictures as a straight read, up to the last B picture', async () => {
  // Each picture is lighter than the last. The AVI holds empty chunks between them.
  await ffmpeg('-f', 'lavfi', '-i', 'nullsrc=s=64x64:r=25:d=3,geq=lum=32+2*N:cb=128:cr=128',
    '-f', 'lavfi', '-i', 'sine=r=48000:d=3', '-c:v', 'mpeg4', '-bf', '2', '-g', '6', '-q:v', '2',
    '-c:a', 'pcm_s16le', '-enc_time_base:v', '1:600', '-fps_mode:v', 'passthrough', join(dir, 'jump.avi'));
  const { all, head, middle } = await withFfmpeg('jump.avi', (ff, blob, config) => {
    const read = (startUs, endUs) => {
      const job = ff.openJob(blob, null, { ...config, fpsNum: 50, parts: [{ startUs, endUs, speed: 1 }] });
      const frames = [];
      try {
        for (let done = false; !done; ) {
          done = job.step() === 0;
          for (let f; (f = job.pull()); ) frames[f.number] = ff.heap[f.planes[0].offset];
        }
        // The player holds a picture until another replaces it.
        for (let i = 1; i < (endUs - startUs) / 20_000; i++) frames[i] ??= frames[i - 1];
        return frames;
      } finally { job.close(); }
    };
    return { all: read(0, 2e6), head: read(0, 160_000), middle: read(520_000, 920_000) };
  });
  assert.ok(all[0] < all[7] && all[7] < all[45]);
  assert.deepEqual(head, all.slice(0, 8));
  assert.deepEqual(middle, all.slice(26, 46));
});

test('where FFmpeg decodes, late pictures are left out ahead of the filters, and lost ones are not even decoded', async () => {
  // Key pictures at 0, 0.4, 0.8 s and so on.
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=4', '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=4', '-c:v', 'mpeg4', '-q:v', '5', '-g', '10', '-c:a', 'aac', join(dir, 'keys.mp4'));
  const r = await withFfmpeg('keys.mp4', (ff, blob, config) => {
    const run = (parts, late, { forSound = false, ...lost } = {}) => {
      const job = ff.openJob(blob, null, { ...config, audio: true, parts: parts.map(([from, until]) => ({ startUs: from * 1e6, endUs: until * 1e6, speed: 1 })) });
      const [seen, left] = [[], []];
      for (let isOver = false; !isOver; ) {
        left.push(job.hurry(late, lost));
        isOver = job.step(forSound) === 0;
        for (let f; (f = job.pull()); ) seen.push(`${f.number}: ${ff.heap.subarray(f.planes[0].offset, f.planes[0].offset + 64 * 64).reduce((sum, x, k) => (sum * 31 + x + k) % 1e9, 0)}`);
        while (job.pullSound());
      }
      job.close();
      return { seen, left: Math.max(...left) };
    };
    const [whole, cut, lost] = [[[0, 3]], [[0, 1.4], [3, 4]], { lostUs: 1e6, nearUs: 1.5e6 }];
    return {
      all: run(whole, null), late: run(whole, 500_000),
      slow: run(whole, null, { ...lost, costUs: 25_000 }), quick: run(whole, null, { ...lost, costUs: 15_000 }), far: run(whole, null, { lostUs: 1e6, nearUs: 1.1e6, costUs: 25_000 }),
      slowBehindSound: run(whole, null, { ...lost, costUs: 25_000, forSound: true }), quickBehindSound: run(whole, null, { ...lost, costUs: 15_000, forSound: true }),
      farBehindSound: run(whole, null, { lostUs: 1e6, nearUs: 1.1e6, costUs: 25_000, forSound: true }), slowestBehindSound: run(whole, null, { lostUs: 1e6, nearUs: 1.7e6, costUs: 70_000, forSound: true }),
      both: run(cut, null), rest: run(cut, null, { skip: true }), restBehindSound: run(cut, null, { skip: true, forSound: true }),
      begun: run([[0.7, 2]], null, { lostUs: 60_000, nearUs: 500_000, costUs: 50_000 }), begunSoon: run([[0.7, 2]], null, { lostUs: 60_000, nearUs: 500_000, costUs: 25_000 }),
    };
  });
  const from = (all, n) => all.seen.filter((_, i) => i < 2 || i >= n); // the first two of a part are always there: the filters give the first once the second is in
  assert.deepEqual([r.all.seen.length, r.all.left, r.both.seen.length], [75, 0, 60]);
  assert.deepEqual([r.late.left, r.late.seen.slice(0, 2), r.late.seen.at(-1)], [480_000, r.all.seen.slice(0, 2), r.all.seen.at(-1)]);
  // What is due before 1 s is lost. It goes on with the first key picture that is in time, the one of 1.2 s; but where the ten pictures from the
  // last late one on are decoded by then, or it is not near, with that. So it does where all the packets are there already.
  assert.deepEqual(r.slow, { seen: from(r.all, 30), left: 1.2e6 });
  assert.deepEqual(r.quick, { seen: from(r.all, 20), left: 0.8e6 });
  assert.deepEqual([r.far, r.slowBehindSound, r.quickBehindSound, r.farBehindSound], [r.quick, r.slow, r.quick, r.quick]);
  assert.deepEqual(r.slowestBehindSound, r.slow, 'the first in time, though the next one is near as well');
  // Where a part begins between key pictures, the one that it is decoded from was cut off: it does not stand in for those that are lost. The next one does,
  // but only where the part's own first one would come more than 0.3 s late.
  if (process.env.LOOK) console.log(r.begun.seen.slice(0, 3).map((one) => `${one} is ${r.all.seen.findIndex((x) => x.split(': ')[1] === one.split(': ')[1])}`).join(', '));
  for (const [begun, first] of [[r.begun, 20], [r.begunSoon, 17]]) assert.deepEqual(begun.seen.map((one) => one.split(': ')[1]), r.all.seen.slice(first, 50).map((one) => one.split(': ')[1]));
  // The rest of a part is given up only once all of its sound is there, but for its key pictures.
  assert.deepEqual(r.restBehindSound.seen, r.both.seen.filter((_, i) => i >= 35 || i % 10 === 0));
  assert.deepEqual(r.rest.seen, r.both.seen);
});

// As phones write it: nearly a second of pictures, then the sound of the same time, and so on.
let phone;
const phoneFile = () => (phone ??= browserFile().then(() => ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', '-movflags', 'empty_moov+default_base_moof', '-frag_duration', '900000', join(dir, 'phone.mp4'))));

test('what plays gets the same pictures and the same sound, whichever of the two is asked for', async () => {
  const at = (name) => join(dir, name);
  await phoneFile();
  await ffmpeg(...SOURCE, '-c:v', 'mpeg4', '-q:v', '5', '-af', 'aselect=gte(t\\,3.6)', '-c:a', 'pcm_s16le', at('late.mkv')); // nothing is waited for that long
  const [pictures, sound48] = [SOURCE.slice(0, 4), ['-f', 'lavfi', '-i', SOURCE.at(-1).replace('44100', '48000')]];
  // The first packet of Opus begins with what its encoder put before the sound.
  await ffmpeg(...pictures, ...sound48, '-c:v', 'mpeg4', '-q:v', '5', '-af', 'asetnsamples=960,aselect=gte(t\\,1.6)', '-c:a', 'opus', '-strict', '-2', at('opus.mkv'));
  // The decoder keeps the last that it got until it gets more or hears that there is none: ahead of a hole, and where the sound ends.
  await ffmpeg(...pictures, ...sound48, '-c:v', 'wmv2', '-q:v', '5', '-af', 'asetnsamples=2048,aselect=lt(t\\,2)+between(t\\,4.1\\,5.2)', '-c:a', 'wmav2', at('keeps.wmv'));
  await ffmpeg(...pictures, '-itsoffset', '0.005', '-f', 'lavfi', '-i', 'sine=d=1:r=48000', '-c:v', 'mpeg4', '-c:a', 'pcm_s16le', at('lag.mkv')); // so little is no hole where a part begins
  for (const [name, PARTS] of [
    ['phone.mp4', [{ startUs: 0.3 * S, endUs: 2.4 * S }, { startUs: 2.4 * S, endUs: 3.1 * S }, { startUs: 0.9 * S, endUs: 1.6 * S, speed: 0.5 }]],
    ['hole.mkv', [{ startUs: 0.5 * S, endUs: 3 * S }, { startUs: 3 * S, endUs: 5.5 * S }, { startUs: 1.5 * S, endUs: 4 * S }, { startUs: 0.5 * S, endUs: 5.5 * S, speed: 2 }]],
    ['opus.mkv', [{ startUs: 0.5 * S, endUs: 4.5 * S }]],
    ['keeps.wmv', [{ startUs: 3.9 * S, endUs: 6 * S }, { startUs: 0.5 * S, endUs: 3 * S }]],
    ['short-sound.mp4', [{ startUs: 0.5 * S, endUs: 5 * S }, { startUs: 0.2 * S, endUs: 1.5 * S, speed: 0.5 }]],
    ['late.mkv', [{ startUs: 0, endUs: 4 * S }, { startUs: 3 * S, endUs: 5 * S, speed: 0.5 }]],
    ['lag.mkv', [{ startUs: 0.5 * S, endUs: 5 * S }, { startUs: 0, endUs: 1.2 * S }]],
    ['apart.mp4', [{ startUs: 0, endUs: 9 * S, speed: 2 }]],
  ]) {
    const all = await withFfmpeg(name, async (ff, blob, config) => {
      const { audioFilters, complete, jobParts, videoFilters } = await import(`${location.origin}/src/edit.js`);
      const reader = ff.openReader(blob, { audio: false });
      const stream = reader.info().streams.find(({ kind }) => kind === 'video');
      reader.close();
      const size = { width: 64, height: 64, fpsNum: 25, fpsDen: 1 };
      const edit = complete({ parts: PARTS }, 1e9);
      const { openOutput } = await import(`${location.origin}/src/files.js`);
      const file = await openOutput(null, null, 'memory');
      const run = (forSound, more = {}, output = null) => {
        const job = ff.openJob(blob, output, { ...config, ...size, audio: true, videoFilters: videoFilters(edit, size), audioFilters: audioFilters(edit), parts: jobParts(stream, edit, size), ...more });
        const [pictures, pieces, heard] = [[], [], []]; // and how much of the sound was there before each of the pictures
        let [samples, most, isOver] = [0, 0, more.audio === false];
        for (let [step, n] = [-1, 0]; step !== 0; n++) {
          step = job.step(forSound(n));
          for (let f; output === null && (f = job.pull()); ) {
            const { offset } = f.planes[0];
            pictures.push(ff.heap.subarray(offset, offset + 64).reduce((sum, x, i) => (sum * 31 + x * (i + 1)) % 1e9, f.number));
            heard.push(isOver ? 1e12 : samples);
          }
          let once = 0;
          for (let s; !isOver && (s = job.pullSound()) !== null; ) {
            if (s === false) isOver = true;
            else pieces.push(s[0]), (once += s[0].length);
          }
          samples += once;
          most = Math.max(most, once);
        }
        job.close();
        const sound = new Float32Array(samples);
        pieces.reduce((n, s) => (sound.set(s, n), n + s.length), 0);
        return { pictures, sound, heard, most };
      };
      // The pictures of a preview without sound, and the sound that an export mixes others into: neither reads ahead.
      const [{ pictures }, { sound }] = [run(() => false, { audio: false }), run(() => false, { mix: true, encodeOutside: false, videoBitRate: 1e6, audioBitRate: 1e5 }, file)];
      let seed = 7;
      const ways = { never: () => false, always: () => true, 'by turns': (n) => n % 2 === 1, 'for a while': (n) => n % 60 >= 30, 'at first': (n) => n < 200, 'at random': () => (seed = (seed * 16807) % 2147483647) % 3 === 0 };
      return { size: [pictures.length, sound.length], ways: Object.entries(ways).map(([how, forSound]) => {
        const r = run(forSound);
        const [off, offBy, more] = [r.pictures.findIndex((x, i) => x !== pictures[i]), sound.reduce((most, x, i) => Math.max(most, Math.abs(x - (r.sound[i] ?? 9))), 0), r.sound.subarray(sound.length).some((x) => x !== 0)];
        return { how, got: [r.pictures.length, off, offBy, more], heard: r.heard, most: r.most }; // where the first other picture is, how far a sample is off, whether more than silence follows
      }) };
    }, { PARTS });
    if (process.env.LOOK) console.log(name, all.size.join(), all.ways.map(({ how, got, most }) => `${how}: ${got}, ${most} at once`).join('; '));
    assert.ok(all.size[0] > 40 && all.size[1] > 40000, `${name}: ${all.size}`);
    for (const { how, got } of all.ways) assert.deepEqual(got, [all.size[0], -1, 0, false], `${name}, asked for sound ${how}`);
    // Who asks for sound alone gets all of a part before the pictures of that, at the last part with its end, and silence bit by bit.
    let endS = 0;
    const wanted = PARTS.map(({ startUs, endUs, speed = 1 }, i) => [(endS += (endUs - startUs) / speed / S), i === PARTS.length - 1 ? 1e12 : endS * 48000 - 50]);
    const { heard, most } = all.ways.find(({ how }) => how === 'always');
    const early = heard.findIndex((n, i) => n < wanted.find(([endS]) => i / 25 < endS)[1]);
    assert.deepEqual([early, most < 9600], [-1, true], `${name}: ${heard[early]} samples when picture ${early} came, up to ${most} at once`);
  }
});

test('slow motion of what a phone wrote has all of its sound, and no decoder gets more pictures than others', async () => {
  await phoneFile();
  const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=codec_type,pts_time', '-of', 'csv=p=0', join(dir, 'phone.mp4')]);
  // Where the sound of the file is not there yet though the pictures are: from when, and how much of them is read before it goes on.
  const behind = [];
  let heard = 0;
  for (const [type, s] of stdout.trim().split('\n').map((line) => line.split(','))) {
    if (type === 'audio') heard = Number(s);
    else if (s - heard > 0.5) behind.at(-1)?.[0] === heard ? (behind.at(-1)[1] = s - heard) : behind.push([heard, s - heard]);
  }
  if (process.env.LOOK) console.log(`the sound lies behind: ${behind.map(([at, by]) => `${at} s by ${by.toFixed(2)} s`).join(', ')}`);
  const [at] = behind.find(([at, by]) => at > 0.5 && by > 0.8);
  // Each plays past such a place.
  for (const [by, speed, seconds] of [['browser', 0.25, 3.6], ['browser', 0.5, 2.4], ['ffmpeg', 0.25, 3.6]]) {
    const r = await played('phone.mp4', { parts: [{ startUs: (at - 1.2 * speed) * S, endUs: (at + (seconds - 1.2) * speed) * S, speed }] }, {}, by);
    const edges = edgesOf(heardOf(r));
    const what = `at ${speed} by ${by}, heard between ${edges}`;
    if (process.env.LOOK) console.log(`${what}, ${r.states}, ${r.gaps} gaps, late: ${r.late}`);
    assert.deepEqual([r.how, r.gaps, r.late, r.states], ['ended', 0, false, ['playing', 'ended']], what);
    assert.ok(edges.length <= 2 && edges[0] < 0.05 && (edges[1] ?? seconds) > seconds - 0.1, what);
  }
  // Of the pictures only those of half a second are made ahead, and the decoder has a few more, though a whole chunk of them lies before the sound.
  const more = await page.run((at) => Promise.all([[1, at - 0.8], [0.25, at - 0.2], [0.25, at + 0.03]].map(async ([speed, from]) => {
    const engine = faulty();
    const media = await engine.open(await bytes('phone.mp4'));
    const playback = media.play({ parts: [{ startUs: from * 1e6, endUs: (from + 5 * speed) * 1e6, speed }] }, { onPicture: (picture) => picture.close() });
    let most = 0;
    while (playback.positionUs < 1.6e6) {
      const { decoded } = await engine.counts('player');
      most = Math.max(most, decoded - (from + (playback.positionUs / 1e6 + 0.5) * speed) * 25); // the first of the file is a key picture
      await new Promise((resolve) => setTimeout(resolve, 20));
    }
    playback.stop();
    engine.close();
    return Math.ceil(most);
  })), at);
  if (process.env.LOOK) console.log(`up to ${more} pictures more than are made`);
  assert.ok(more.every((n) => n > 0 && n <= 16), `${more}`);
});

test('pictures that lie behind the sound in the file are not said to be there before they are, in slow motion neither', async () => {
  await browserFile();
  await ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', '-chunk_duration', '1000000', join(dir, 'sound-first.mp4')); // but for the first pictures
  const [aheadUs, state] = await page.run(async () => {
    const media = await load('sound-first.mp4');
    const playback = media.play({ parts: [{ startUs: 0.7e6, endUs: 1.5e6, speed: 0.25 }] }, { onPicture: (picture) => picture.close() });
    const { take } = playback;
    let [lastUs, most] = [0, 0];
    playback.take = (what) => {
      lastUs = what.atUs ?? lastUs;
      if (what.picturesUntilUs < Infinity) most = Math.max(most, what.picturesUntilUs - lastUs);
      take.call(playback, what);
    };
    await playback.done;
    await media.close();
    return [most, playback.state];
  });
  if (process.env.LOOK) console.log(`up to ${aheadUs / S} s of pictures more than there were`);
  assert.ok(state === 'ended' && aheadUs > 0 && aheadUs < 0.4 * S, `${state}, ${aheadUs}`); // each stays for 0.16 s
});

test('where FFmpeg decodes, a picture at a cut or a little behind it says at once until when the one before the cut is on screen', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=64x64:r=25:d=3', '-c:v', 'mpeg4', '-q:v', '5', '-g', '10', join(dir, 'cuts.mp4'));
  const all = await withFfmpeg('cuts.mp4', (ff, blob, config) => [2e6, 1.988e6].map((startUs) => {
    const job = ff.openJob(blob, null, { ...config, parts: [{ startUs: 0, endUs: 0.4e6, speed: 1 }, { startUs, endUs: 2.8e6, speed: 1, fromUs: startUs + 19_000 }] });
    const gave = []; // how many at once
    for (let isOver = false; !isOver; ) {
      isOver = job.step() === 0;
      let n = 0;
      while (job.pull()) n++;
      if (n > 0) gave.push(n);
    }
    job.close();
    return gave;
  }));
  // Those of the first part, the last of them once the other part has a picture, and then those of that.
  for (const gave of all) assert.deepEqual([gave.length >= 29, gave.slice(0, 28).every((n) => n === 1)], [true, true], `${gave}`);
});

test('where FFmpeg is slower than the film, it goes on with a key picture that is near, and never stands still for long', async () => {
  const film = (name, g) => ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=1280x720:r=25:d=4', '-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*t*440):s=48000:d=4', '-c:v', 'mpeg4', '-q:v', '5', '-g', String(g), '-c:a', 'pcm_s16le', join(dir, name));
  await Promise.all([film('often.mkv', 10), film('once.mkv', 300)]);
  const all = await page.run(async () => {
    const out = [];
    for (const name of ['often.mkv', 'once.mkv']) {
      const engine = faulty({ decode: 'ffmpeg' });
      const media = await engine.open(await bytes(name));
      engine.fail('player', { fault: 'slow-step', ms: 70, decode: true }); // 40 are between two pictures
      const c = new OffscreenCanvas(32, 18).getContext('2d', { willReadFrequently: true });
      const [states, seen] = [[], []];
      let last = '';
      const playback = media.play({}, {
        onState: (state) => states.push(state),
        onPicture: (picture) => {
          c.drawImage(picture, 0, 0, 32, 18);
          picture.close();
          const now = c.getImageData(0, 0, 32, 18).data.join();
          if (now !== last) seen.push(performance.now());
          last = now;
        },
      });
      await playback.done;
      out.push({ name, states, pictures: seen.length, longestMs: Math.max(...seen.map((at, i) => (seen[i + 1] ?? performance.now()) - at)) });
      engine.close();
    }
    return out;
  });
  if (process.env.LOOK) console.log(JSON.stringify(all));
  for (const { name, states, longestMs } of all) assert.ok(states.join() === 'playing,ended' && longestMs < 1500, `${name}: ${states}, ${longestMs}`);
  const [often, once] = all.map(({ pictures }) => pictures);
  assert.ok(often > 16 && often < 70 && once >= 5 && once < 70, `${often} and ${once} pictures in 4 s`); // two a second is what comes of those that are late
});

// Pictures that get lighter to the right and stay for half a second each: the first pixel says which piece of them is seen.
let ramp = null;
const rampFile = () => (ramp ??= ffmpeg('-f', 'lavfi', '-i', "nullsrc=s=320x180:r=2:d=4,geq=lum='20+X/2':cb=128:cr=128", '-c:v', 'mpeg4', '-q:v', '1', join(dir, 'ramp.mp4')));

test('where frames come too late, few are made, each of its own moment, and of the others it is said that they were left out', async () => {
  await rampFile();
  const all = await withFfmpeg('ramp.mp4', async (ff, blob, config) => {
    const { complete, jobParts, jobViews, videoFilters, viewsOf } = await import(`${location.origin}/src/edit.js`);
    const reader = ff.openReader(blob, { audio: false });
    const stream = reader.info().streams.find(({ kind }) => kind === 'video');
    reader.close();
    const size = { width: 320, height: 180, fpsNum: 25, fpsDen: 1 };
    return [[null, 0, 8], [ZOOMS, 0, 8], [ZOOMS, 25, 8], [ZOOMS, 0, 1], [ZOOMS, 0, 8, 40, 50], [ZOOMS, 0, 8, null, null, 5]].map(([zooms, fromNumber, slow, first = null, last, late = 0]) => {
      const edit = complete({ zooms }, 4e6);
      const job = ff.openJob(blob, null, {
        ...config, ...size, parts: jobParts(stream, edit, size, { fromUs: fromNumber * 4e4 }), videoFilters: videoFilters(edit, size, { fromNumber }), views: jobViews(edit, size, fromNumber),
      });
      const viewOf = viewsOf(edit, size);
      // Each that is made takes the time of `slow` frames, and those from `first` to `last` wait for whoever joins them with others.
      let [due, next] = [fromNumber + late, first]; // the first may be asked for late as well
      const given = [];
      const pull = () => {
        for (let f; (f = job.pull(due - fromNumber)) || job.waits; ) {
          if (f) {
            const { number, isLeftOut } = f;
            given.push({ number, isLeftOut, due, light: ff.heap[f.planes[0].offset], wanted: 20 + 160 * (viewOf(number)?.x ?? 0) });
            if (!isLeftOut) due += slow;
          } else {
            next = next < last ? next + 1 : null;
            job.join(null, null, next);
          }
        }
      };
      job.join(null, null, first);
      while (job.step() !== 0) pull();
      pull();
      job.close();
      return given;
    });
  }, { ZOOMS: [{ fromUs: 0, untilUs: 4e6, x: 0.75, y: 0, width: 0.25 }] });
  const [plain, near, later, quick, joined, late] = all;
  // Eight pictures stay for 12 or 13 frames each. Of all that show the same piece one is made, which then is there for each of them.
  for (const [what, given, from, least, most] of [['plain', plain, 0, 100, 100], ['near', near, 0, 8, 40], ['later', later, 25, 6, 40], ['joined', joined, 0, 8, 40], ['quick', quick, 0, 60, 100], ['late', late, 0, 8, 40]]) {
    const made = given.filter(({ isLeftOut }) => !isLeftOut);
    if (process.env.LOOK) console.log(what, made.map(({ number, due }) => `${number} for ${due}`).join(', '));
    assert.deepEqual(given.map(({ number }) => number), Array.from({ length: 100 - from }, (_, n) => from + n), what);
    assert.ok(made.length >= least && made.length <= most, `${what}: ${made.length} frames were made`);
    for (const { number, isLeftOut, due, light, wanted } of given) assert.ok(isLeftOut ? number < due : Math.abs(light - wanted) <= 3, `${what}, frame ${number} for ${due}: ${light} instead of ${wanted}`);
  }
});

test('a preview that starts over forgets which pieces were seen, and a piece is seen in whole frames', async () => {
  await rampFile();
  const [seen, refused] = await withFfmpeg('ramp.mp4', async (ff, blob, config, code) => {
    const { complete, jobParts, jobViews } = await import(`${location.origin}/src/edit.js`);
    const reader = ff.openReader(blob, { audio: false });
    const stream = reader.info().streams.find(({ kind }) => kind === 'video');
    reader.close();
    const size = { width: 320, height: 180, fpsNum: 25, fpsDen: 1 };
    const edit = complete({ zooms: ZOOMS }, 4e6);
    const [parts, views] = [jobParts(stream, edit, size), jobViews(edit, size)];
    const open = (views) => ff.openJob(blob, null, { ...config, ...size, parts, videoFilters: '', views });
    const job = open(views);
    const first = () => {
      for (let f; ; job.step()) if ((f = job.pull())) return ff.heap[f.planes[0].offset];
    };
    const seen = [first()];
    job.restart(parts, '');
    seen.push(first());
    job.restart(parts, '');
    job.see(views);
    seen.push(first());
    job.close();
    return [seen, [[0.1, 0.9], [0, 1.5], [0.5, 3], [3, 3], [NaN, 3], [0, Infinity]].map(([first, end]) => code(() => open([{ ...views[0], first, end }]).close()))];
  }, { ZOOMS: [{ fromUs: 0, untilUs: 4e6, x: 0.5, y: 0, width: 0.5, easeUs: 0 }] });
  for (const [i, wanted] of [100, 20, 100].entries()) assert.ok(Math.abs(seen[i] - wanted) < 4, `${seen}`);
  assert.deepEqual(refused, Array(6).fill(-10003));
});

test('a decoder that is stuck does not hold up who cancels', async () => {
  await browserFile();
  const r = await page.run(async () => {
    const engine = faulty();
    const media = await engine.open(await bytes('h264.mp4'));
    const out = [];
    for (const [who, work] of [
      ['screen', (signal) => media.thumbnails([1e6], () => {}, { signal })],
      ['exporter', (signal) => media.export({}, { signal })],
    ]) {
      const abort = new AbortController();
      const stuck = engine.told(who, 'stuck');
      engine.fail(who, { fault: 'stuck' });
      const done = work(abort.signal).then(() => 'finished', (error) => error.reason);
      await stuck;
      const at = performance.now();
      abort.abort();
      out.push(await done, performance.now() - at < 2000);
    }
    const at = performance.now();
    await media.close(); // waits until nothing works on the file any more
    out.push(performance.now() - at < 2000);
    engine.close();
    return out;
  });
  assert.deepEqual(r, ['cancelled', true, 'cancelled', true, true]);
});

test('one export at a time, and what is closed says so', async () => {
  const r = await page.run(async () => {
    const engine = new Engine();
    const media = await engine.open(await bytes('mpeg4.mp4'));
    const why = async (work) => {
      try {
        await work();
        return 'none';
      } catch (error) {
        return error.reason;
      }
    };
    const edit = { parts: [{ startUs: 0, endUs: 1e6 }] };
    const first = media.export(edit);
    const out = [await why(() => media.export(edit))];
    const { file } = await first;
    out.push((await file.arrayBuffer()).byteLength === file.size, await why(() => media.export(edit)));
    // The worker for single pictures ends, and another one takes its place.
    engine.screen.stop({ reason: 'failed', message: 'As when the browser ends it.' });
    out.push((await media.frame(1e6)).width);
    const sound = await engine.open(await bytes('sound.m4a'));
    out.push(await why(() => sound.frame(0)), await why(() => sound.thumbnails([0], () => {})), (await sound.peaks(3)).length);
    await media.close();
    await media.close();
    for (const work of [() => media.frame(0), () => media.peaks(3), () => media.plan(), () => media.play(), () => media.export()]) out.push(await why(work));
    engine.close();
    await sound.close();
    out.push(await why(() => sound.peaks(3)), await why(() => engine.load()), await why(async () => engine.open(await bytes('sound.m4a'))));
    return out;
  });
  assert.deepEqual(r, ['busy', true, 'none', 640, 'no-picture', 'no-picture', 3, ...Array(8).fill('closed')]);
});

test('playing to the end of a video that ends between two frames, and from beyond it', async () => {
  const short = await played('mpeg4.mp4', { parts: [{ startUs: 0, endUs: 0.09 * S }] }, { fromUs: 0.085 * S });
  assert.deepEqual([short.how, short.at], ['ended', [40000]]);
  const all = await page.run(async () => {
    const media = await load('mpeg4.mp4');
    const { width } = await media.frame(0.085e6, { edit: { parts: [{ startUs: 0, endUs: 0.09e6 }] } });
    return width;
  });
  assert.equal(all, 640);
});

test('where the sound has a hole or ends, no more pictures are made ahead than elsewhere, and where the pictures end not all sound', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=1.4', '-f', 'lavfi', '-i', 'sine=d=50:r=48000', '-c:v', 'mpeg4', '-c:a', 'pcm_s16le', join(dir, 'short-pictures.mkv'));
  const all = await page.run(async () => {
    const out = [];
    for (const [name, fromUs] of [['mpeg4.mp4', 1.4e6], ['hole.mkv', 1.4e6], ['short-sound.mp4', 1.4e6], ['short-pictures.mkv', 1e6]]) {
      const media = await load(name);
      const playback = media.play({}, { fromUs, onPicture: (picture) => picture.close() });
      playback.pause();
      await new Promise((resolve) => setTimeout(resolve, 1500));
      out.push([name, playback.pictures.length, (playback.soundUntilUs - fromUs) / 1e6]);
      playback.stop();
      await media.close();
    }
    return out;
  });
  if (process.env.LOOK) console.log(all.map(([name, pictures, sound]) => `${name}: ${pictures} pictures and ${sound} s of sound ahead`).join(', '));
  // One that is due is waited for with half a minute of sound at most.
  for (const [name, pictures, sound] of all) assert.ok(pictures > 5 && pictures <= 15 && sound > 0.4 && sound < (name === 'short-pictures.mkv' ? 32 : 1), `${name}: ${pictures} pictures, ${sound} s of sound`);
});

test('the clock does not stop where the sound has a hole or ends, whoever makes the pictures', async () => {
  const all = await page.run(async () => {
    const out = [];
    for (const [name, us] of [['hole.mkv', 1e6], ['short-sound.mp4', 1e6]]) {
      const media = await load(name, 'ffmpeg');
      const playback = media.play({}, { fromUs: us - 3e5, onPicture: (picture) => picture.close() });
      playback.pause(); // so that nothing depends on how fast this machine is
      const start = performance.now();
      while (Math.min(playback.untilUs, playback.picturesUntilUs) < us + 1.5e5 && performance.now() - start < 5000) await new Promise((resolve) => setTimeout(resolve, 20));
      out.push([name, playback.untilUs / 1e6, playback.picturesUntilUs / 1e6]);
      playback.stop();
      await media.close();
    }
    return out;
  });
  // Half a second ahead of 0.7 s, and no further: a hole has silence for as long as is asked for.
  for (const [name, until, pictures] of all) assert.ok([until, pictures].every((s) => s > 1.15 && s < 1.5), `${name}: the clock can go to ${until}, pictures to ${pictures}`);
});

/** What `work(ff, blob, config, code)` gives in a worker with nothing but FFmpeg, where `code` is what a bare call answers. */
const withFfmpeg = (name, work, { START = 0, ZOOMS = null, PARTS = null } = {}) => page.run(async (name, work, START, ZOOMS, PARTS) => {
  const code = `
    import { loadFfmpeg } from '${location.origin}/src/load.js';
    onunhandledrejection = ({ reason }) => { throw reason; };
    const [START, ZOOMS, PARTS] = [${START}, ${JSON.stringify(ZOOMS)}, ${JSON.stringify(PARTS)}];
    const config = {
      parts: [{ startUs: 0, endUs: 1e6, speed: 1 }], video: true, audio: false, decodeOutside: false, encodeOutside: true,
      width: 64, height: 64, fpsNum: 25, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: 'scale=64:64', audioFilters: '',
    };
    const code = (call) => { try { return Number(call() ?? 0); } catch (error) { return error.code ?? String(error); } };
    onmessage = async ({ data }) => postMessage(await (${work})(await loadFfmpeg(), data, config, code));`;
  const worker = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
  const done = new Promise((resolve, reject) => Object.assign(worker, { onmessage: ({ data }) => resolve(data), onerror: (event) => reject(new Error(event.message)) }));
  worker.postMessage(await bytes(name));
  return done.finally(() => worker.terminate());
}, name, String(work), START, ZOOMS, PARTS);

// Stored size, shape of a pixel, size shown. The C tests hold the bridge against the same rows (`test_shapes`): change both.
const SHAPES = [
  [64, 48, 1, 1, 64, 48], [64, 48, 2, 1, 128, 48], [64, 48, 11, 10, 70, 48],
  [64, 48, 1, 2, 64, 96], [64, 48, 10, 11, 64, 53], [64, 48, 8, 9, 64, 54],
  [4096, 64, 4, 1, 16384, 64], [4096, 64, 32, 1, 4096, 2], // too wide, so lower
  [64, 4096, 1, 4, 64, 16384], [64, 4096, 1, 32, 2, 4096], // too high, so narrower
  [4096, 64, 1000, 1, 4096, 64], [64, 4096, 1, 1000, 64, 4096], // no shape at all
];

test('pixels of any shape give the size here that upright pictures have in the bridge', async () => {
  const at = (name) => join(dir, name);
  for (const [i, [w, h, num, den, ...size]] of SHAPES.entries()) {
    await ffmpeg('-f', 'lavfi', '-i', `testsrc2=s=${w}x${h}:r=25:d=0.2,format=yuv420p,setsar=${num}/${den}:max=1000`, '-c:v', 'ffv1', at(`shape-${i}.mov`));
    await ffmpeg('-display_rotation', '90', '-i', at(`shape-${i}.mov`), '-c', 'copy', at(`shape-${i}-side.mov`));
    for (const [name, shown] of [[`shape-${i}.mov`, size], [`shape-${i}-side.mov`, size.toReversed()]]) {
      const [stored, upright] = await withFfmpeg(name, (ff, blob) => [false, true].map((upright) => {
        const reader = ff.openReader(blob, { upright });
        const [stream] = reader.info().streams;
        reader.close();
        return stream;
      }));
      assert.deepEqual([stored.width, stored.height], [w, h], name);
      // FFmpeg leaves out by itself a shape that would make a side vanish.
      if (Math.max(num, den) < 1000) assert.deepEqual([stored.sarNum, stored.sarDen], [num, den], name);
      const here = uprightSize(stored);
      assert.deepEqual([[here.width, here.height], [upright.width, upright.height]], [shown, shown], name);
      const edited = editedSize(stored, complete({}, 2 * S));
      assert.deepEqual([edited.width, edited.height], shown.map((n) => Math.round(n / 2) * 2), `${name}, edited`);
      if (Math.max(w, h) > 64) continue; // more than encoders take
      const { video } = await exported(name, `${name}.mp4`, {}, {}, 'ffmpeg');
      assert.deepEqual([video.width, video.height, video.sample_aspect_ratio ?? '1:1'], [edited.width, edited.height, '1:1'], `${name}, exported`);
    }
  }
});

test('handles of another kind are no jobs, nor jobs something else', async () => {
  const { good, ...calls } = await withFfmpeg('mpeg4.mp4', (ff, blob, config, code) => {
    const reader = ff.openReader(blob);
    const job = ff.openJob(blob, null, config);
    const [c, h, p] = [ff.core, reader.handle, ff.cells];
    const gif = { handle: ff.withBytes(new TextEncoder().encode('/none.gif'), (p, n) => c._pion_ffmpeg_web_gif_open(p, n, 64, 64)) };
    const as = {
      restart: () => c._pion_ffmpeg_web_job_restart(h, p, 1n, p, 1, 0), step: () => c._pion_ffmpeg_web_job_step(h, 0, p),
      frame: () => { ff.heap.set([110, 118, 49, 50, 0], p); return c._pion_ffmpeg_web_job_frame(h, p, 4n, 2, 2, p); }, // nv12
      push: () => c._pion_ffmpeg_web_job_push(h, 0n, 0n, 1, 0, 2, 2, 0),
      pushEnd: () => c._pion_ffmpeg_web_job_push_end(h), pull: () => c._pion_ffmpeg_web_job_pull(h, 0n, p),
      views: () => c._pion_ffmpeg_web_job_views(h, p, 1, 0n), waiting: () => c._pion_ffmpeg_web_job_waiting(h),
      pullSound: () => c._pion_ffmpeg_web_job_pull_sound(h, p), pushSound: () => c._pion_ffmpeg_web_job_push_sound(h, p, 1), packet: () => c._pion_ffmpeg_web_job_packet(h, p, 1n, 0n, 0),
      position: () => c._pion_ffmpeg_web_job_position(h), finish: () => c._pion_ffmpeg_web_job_finish(h), close: () => c._pion_ffmpeg_web_job_close(h),
      readsJob: () => c._pion_ffmpeg_reader_info(job.handle, p, p + 136), scansJob: () => c._pion_ffmpeg_web_reader_scan(job.handle, p),
      closesJob: () => c._pion_ffmpeg_reader_close(job.handle),
      gifPush: () => c._pion_ffmpeg_web_gif_push(gif.handle, h),
      gifColours: () => c._pion_ffmpeg_web_gif_colours(h), gifFinish: () => c._pion_ffmpeg_web_gif_finish(job.handle, 1n), gifClose: () => c._pion_ffmpeg_web_gif_close(job.handle),
      closesGif: () => c._pion_ffmpeg_web_job_close(gif.handle),
    };
    const out = Object.fromEntries(Object.entries(as).map(([name, call]) => [name, code(call)]));
    out.good = reader.info().streams.length > 0 && job.step() >= 0;
    return out;
  });
  assert.ok(good && Object.keys(calls).length === 22);
  for (const [name, code] of Object.entries(calls)) assert.equal(code, -10001, name);
});

// Each side of the sound that a playback gave, or that is in a file.
const sidesOf = async (r) => {
  if (r.path === undefined) {
    return [r.sound, r.right].map((side) => {
      const bytes = Buffer.from(side, 'base64');
      return new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length));
    });
  }
  const { stdout } = await ffmpeg('-i', r.path, '-ar', '48000', '-f', 'f32le', '-');
  const all = new Float32Array(stdout.buffer.slice(stdout.byteOffset, stdout.byteOffset + stdout.length));
  return [0, 1].map((side) => all.filter((_, i) => i % 2 === side));
};

/** How loud a tone of `hz` is in a tenth of a second of `wave`, `at` seconds in. */
function tone(wave, hz, at) {
  let [a, b] = [0, 0];
  const from = Math.round(at * 48000);
  for (let i = 0; i < 4800; i++) {
    a += wave[from + i] * Math.sin((2 * Math.PI * hz * i) / 48000);
    b += wave[from + i] * Math.cos((2 * Math.PI * hz * i) / 48000);
  }
  return Math.hypot(a, b) / 2400;
}

// 0.25 loud: 1000 Hz up to 2 s and then 3000 Hz on the left, 1500 Hz on the right; and 5 s of 2000 Hz on one channel at another rate.
const music = async () => {
  const at = (name) => join(dir, name);
  await Promise.all([
    ffmpeg('-f', 'lavfi', '-i', 'aevalsrc=0.25*sin(2*PI*t*if(lt(t\\,2)\\,1000\\,3000))|0.25*sin(2*PI*t*1500):s=48000:d=8', at('music.wav')),
    ffmpeg('-f', 'lavfi', '-i', 'aevalsrc=0.25*sin(2*PI*t*2000):s=44100:d=5', '-c:a', 'alac', at('one-side.m4a')),
  ]);
};

test('a zoom on the only picture of an MP4 shorter than half a frame is kept', async () => {
  const name = 'short-zoom.mp4';
  await ffmpeg('-f', 'lavfi', '-i', 'color=black:s=160x96:r=30:d=1', '-vf', 'drawbox=x=80:w=80:h=96:color=white:t=fill',
    '-c:v', 'mpeg4', join(dir, 'halves.mp4'));
  await exported('halves.mp4', name, {}, { copy: 'never' });
  const parts = [{ startUs: 166_667, endUs: 174_000 }];
  for (const by of ['browser', 'ffmpeg']) for (const untilUs of [7333, S]) {
    const edit = { parts, zooms: [{ fromUs: 0, untilUs, easeUs: 0, x: 0.5, y: 0.25, width: 0.5 }] };
    const r = await exported(name, 'near-' + by + untilUs + '.mp4', edit, { copy: 'never' }, by);
    const { stdout } = await ffmpeg('-i', r.path, '-vf', 'scale=1:1,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
    assert.ok(stdout.length === 1 && stdout[0] > 220, by + ' file: ' + [...stdout]);
    const light = await page.run(async (name, by, edit) => {
      const media = await load(name, by);
      const c = new OffscreenCanvas(16, 10).getContext('2d');
      const read = (picture) => {
        c.drawImage(picture, 0, 0, 16, 10);
        picture.close();
        return c.getImageData(3, 5, 1, 1).data[0];
      };
      const seen = [read(await media.frame(0, { edit }))];
      await media.play(edit, { onPicture: (picture) => seen.push(read(picture)) }).done;
      await media.close();
      return seen;
    }, name, by, edit);
    assert.ok(light.length === 2 && light.every((n) => n > 220), by + ' still and playback: ' + light);
  }
});

test('an MP4 shorter than half a frame keeps a picture and the overlay on it', async () => {
  const name = 'short-cut.mp4';
  await ffmpeg('-f', 'lavfi', '-i', 'color=black:s=160x96:r=30:d=1', '-f', 'lavfi', '-i', 'sine=r=48000:d=1',
    '-vf', 'drawbox=color=white:t=fill:enable=eq(n\\,15)', '-c:v', 'mpeg4', '-c:a', 'aac', join(dir, 'short-source.mp4'));
  await exported('short-source.mp4', name, {}, { copy: 'never' });
  const light = async (path) => {
    const { stdout } = await ffmpeg('-i', path, '-vf', 'scale=1:1,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
    return stdout[0];
  };
  const over = { pixels: [80, 48], colour: 'white', x: 0, y: 0, width: 1, height: 1, move: { x: 0.1, y: 0, width: 0.9, height: 1 } };
  for (const by of ['browser', 'ffmpeg']) {
    // At 30 fps the filter rounds the length up to two frames at 49,400 µs.
    for (const [us, count] of [[1, 1], [7333, 1], [16_066, 1], [16_067, 1], [49_399, 1], [49_400, 2]]) {
      const parts = [{ startUs: 166_667, endUs: 166_667 + us }];
      const r = await exported(name, 'short-' + by + us + '.mp4', { parts }, { copy: 'never', overlays: [over] }, by);
      assert.equal(Number(r.video.nb_read_frames), count, by + ' ' + us);
      if (us === 7333) assert.equal(r.audio.codec_name, 'aac');
      assert.ok(await light(r.path) > 200, 'the moving overlay is missing from the first picture');
    }
    const white = { startUs: 500_000, endUs: 507_333 };
    const black = { startUs: 166_667, endUs: 174_000 };
    const inFront = { ...white, atUs: 0, box: { x: 0, y: 0, width: 1, height: 1 } };
    for (const [what, edit, bright] of [
      ['one', { parts: [white] }, true],
      ['two', { parts: [white, black] }, false],
      ['back', { parts: [black, white] }, true],
      ['over', { parts: [black], over: [inFront] }, true],
      ['after', { parts: [black], over: [{ ...inFront, atUs: 8000 }] }, false],
    ]) {
      const r = await exported(name, 'short-' + by + what + '.mp4', edit, { copy: 'never' }, by);
      assert.equal(Number(r.video.nb_read_frames), 1);
      const level = await light(r.path);
      assert.ok(bright ? level > 200 : level < 20, by + ' ' + what + ' ' + level);
    }
  }
});

test('a video without sound plays from behind the end of its music as it does without any', async () => {
  await music();
  const r = await page.run(async () => {
    const [video, sound] = [await load('silent.mp4'), await load('music.wav')];
    const playback = video.play({}, { fromUs: 1e6, sounds: [{ media: sound, endUs: 0.5e6 }] });
    const { isHeard } = playback;
    const how = await playback.done;
    for (const media of [video, sound]) await media.close();
    return [isHeard, how];
  });
  assert.deepEqual(r, [false, 'ended']);
});

test('a seek into an HE-AAC v2 track preserves the two channels', async () => {
  // ffmpeg -f lavfi -i 'aevalsrc=gte(t\,0.0)*0.11*sin(2*PI*506*t)|gte(t\,0.0)*0.12*sin(2*PI*863*t):s=48000:d=2.75'
  //   -c:a aac_at -profile:a 28 -b:a 20k -ar 48000 -ac 2 full.m4a
  // ffmpeg -ss 0.6 -i full.m4a -c copy stereo.m4a
  // The first stereo header is gone. FFmpeg reports HE-AAC here.
  const name = 'stereo.m4a';
  const data = [
    'H4sIAAAAAAAC/5VYCTiU3ds/M/Z9ZBeZEVKUfanIWilS2VPZGrKTmURZHkKSNYoWSwvJEhUh29iXspRsr7KkLKU3smaY53vG8jbv//uu77',
    'u+udzXOc85z3Puc9/3794AAESciP7ex5R1sACgAXV0IXh5IKQIAGB28nF0BID/qgfengiWlVIteETDsDgdeQMpxdnqQvhRzTi8Mn+3f4rt',
    '8u9mYD3FC79BpbT0xzCUpBE78WxwgK/8FiGLcOBg38dewOxxRu7V6N/fLU6K2Yrhw8/4qb3Ll7RMbfobS+fHH3IZYQcctqKiGjGgGTABit',
    'ItCyxfmC5GN/tuRcFwwfLehRUYdrw1x9rU8a4Mi45K3PIYgHoDvQd8YOrH0eHO+iv7FcICpvx7n1dF3IkdeML2Uly3sWf6VyVECbsZkWyk',
    '2uBmSQh60/EzHoBBhgwbCOEnGAHdw09AdABFQqTbYKjDHH+I945tBlxMXoW14BIhzxCVBbKyBHrscet8PFCNk9qrmIv9Ek2Y05T765TA3y',
    'b8lkL7KJfKSwJULxyTLU43sY3otc8ZkOLnfnVcGVKovg3UoAmBDIQdwwiEaYtEJt4ooPQYcsOw1uKYmDuzBEQJ8GLg8hBMvpBzWLtVszyz',
    '58YMY0gRYBw93z14GQWeehAIvymzMNH8XaCx9OiI9IAETtxB5Ra55PjTdGWdkJKqWWPjpIM9Z8SwqQofrsjT+XGuK9RGEBUeCjCIPleUkt',
    'YZMrM0icFH0qrhl7y/6DQqn6vkxd1DrvZZtVS8SGrRMXMvvoBDzOBKgKe7b9JndcfYe0yL4pX5Ps1gK4nI1omciZ4mCYdhELiogzkEEVSd',
    'cXHj9CUXRzvh55rBcOOLmU6udNJbbYYKbu68QqBo8Brrn2RetLf1de2ENJtDiprLkFUXtv33vcBwlbAucfuGUaXR1NNT+rWZBy8GBfQBjm',
    'FrhgmEESrSTvgcmpERAiKb2NPlwjwIkxyjNAY3krXEtOAFXWWGhX1ECfSN9GsTwOlQ6/tMnRpFS4dPbvyt07JC8v2j51F+/TYzO6DSAYH0',
    '5LM7siYSz38qNpg3zysJsm5TrlZHVTBpV1JVJceObg6hA4COqqt1KHBy4wR1+Qa/T3lRhIKq4SZRM1Ews2BnwFBQM8QNgJZSaLc+Dyqt8b',
    'aMbwLXVMLnMly6TFg0I5ODUnw3n03cACFtTBTIM/zEbsfyeUR8PTvNbCmZcbI9RD2CQEbUWbSmTjoMiYcdg7VC9Img4v6GkXDRe9Q74Ocj',
    'WvCPqF+scU9LwqM7Q2I/A3AlibRK0mQQ5v/kx2FyEveyjzD1IeweaoY7PDCn63uAq8l0ikY/xwfGrCa213E/HSlL8E3gheqU00ZYsdUBwU',
    '7tEAgMr+lzzXKYwhNR3CzjwV50S+RjATAMR7Chqy6phiUB/+SGm9qgf4cUKfkN3xu2bMarNz5NEngbTA5d9WCQBZcz880os9wT933E0qGu',
    'A066vHbivIG3ysyP/qwib60WSv9A42bAOYSOlEV1sxWlGBM7KAW9TZNr2a/uLAwzg2VH7X7KtQggGEwkz8WiCMo8abILd8G12uPthW665i',
    '3Ku/ku7FSdzkfPUe20xHBHYGACXi1rZ7FIH3ZWBpxgaV0YbCgOS5LK7W2xnavsgH8KAbkfo5kSkGkLriYKoO4SH6A5TiYd+Zk1/Jxx30pf',
    'fO6DSy9TP+DMC3eeo8M0Pq46tdjl5kkRuSf92u/OY6n+zmAnj+Er9YCeCkUmgQigiglBI0hc2UAiRjclTmN2QYaSOkVerYadvYaZamYbMC',
    'h7eIjIqH0dZVKLnc0NZT/zMMczO9/o2S+QNxNzdf+AxaIKvd7pJBbNOuud53USu2qETno8KYn7QOIY3reOej879DlmYIew2oyBCOiNjrld',
    'WYkj2ywhQZCDMYBOaXVlOz0wrUHV3ACoQsVz7i+aGb0TlXts1J6nSMmKRQsu1T866vulVuO89uftTaw/zuOMCydFZRK+/jj+Iy0NeKHXEc',
    'GuBwTvY0EdQCCxsgE+bt2U5DyYXO0VB/9k0vI+eCX6hW1LYVQG8EyXJl39HeYhYXrii1ZWqhkz0ayuKEugwhLjn/UyUda7cp/RVLscdKO6',
    '8f4nnceUYVrc2TthAD3C5JcSdAKrEslgj7laL226pZryeHQOpgifqn5gbq2TJvkOXwiYdm7hv0Y03XXWqfJt1E4yW+MsqvGuXPPIZRHyjh',
    'su3SNWiXPOg+9ljkg+CNPeV0l3VVkkMlACDNKtYw0x1PMMbTQVatMIL9w6r87PfAHkuGWNKwEwhcy+IOx3/T7v3ZsKHwHAJyRiDRuufy8q',
    'nw9tG9/y+/kv29gi6XQWrxG2C4lNqem+rqL72BrafP6yYCP1mXtW7zEubzuurNoZYUuLb1Qx0CaxU5lOKEFm3JprTPWxEgrho72PgudGm0',
    'ThlXSjbYfbC8hYiWl9pdRh4BjoYvCdveFwWt+z2NOJg5kfXWchvcCQszxX335plPl0LuXUbd2yg8KDK0WEJtOWe7wyo3K8UcGaK3Z/sqUg',
    'aKRnFsauZcuY9eTF8yBdKnhScSUYBv5MPTWYXQHCSL4bYFvBvk4dtekp7d/+l3CuYfvskcDtkoadAakXDvvRRsAEND0jNQIuKYVtqi7MGc',
    'fKXOvy/UvBstllmLJ8N/VbAINywr0t6OMS9e6vAWPLpTNcCpD8DQ+Nl0mP1BM+YXfpGwv/LRYqXNES5BAYlknGsVdbxNC/taTLtT89eVlT',
    'LsIULgJqIc5rOZERB7G7YzrQEPBeA8emwd5ys8xOBD/Dz8PkKH2R7KdC3tWnYttIwD2RSJpVzyz3xX1e6Zn87heE2ZPV+O1J0yTOzaCKYU',
    'bclzP+xleVU4enxW2iNbzb+VBCJEWdlwnGtqFnsYzTu9djSL08KgzzhQNCYsecEmS0Dsgw+imYnEYJCoZDdn45XqtffdN5K5LtLknmWYWM',
    'hW/PNXqvaf+gVdnmt6Gt3/YKx/LGKVo3UsPg4jFUN6ICYFOIHLWCoLdwVtWQKAx3vxS7MPvrhg50dOXgTX4SaP3VmdBjZah2k62kvSZW9R',
    '6+XJCVr3zx+sGgrORx/wN/5yqLlipq3d/TTafz1kVyTzLh9rHaA1MQoBEC/UYeCeaIEMtKmeuBQi/leGxAYAzckK4Fl3LZyX3V7DBhAQ+/',
    'SRfZQ4xHTu2jL7WSf7GkKStucoPupWR4QbbCaINWlnIaj01e/LKh8V/G/vtUGeWsPb65DkRn53PnjE5S5mjLFxSaytkbfPvHUmHsU/MLar',
    'BIwPcheMnNcU4lbS4BK6kiFeWBBcywlmsU6y0fx4KJ/cbvT4+YZX94cdfd7EV3JMmkv/vL4R3Gcdm0ZQWHAjOGWlZQlMIscJtBQnwLc21v',
    'b1wwHSwwlB4Mz3Rxf9G0cY9xtgg5BsLUzLWB12zHItGj9kllcEtukV/i87Ke+oo0Yk++zw3BiRQGUfir6F5ftRy8kahkAd+kjhzsxjX2Ly',
    'U26vIw2iFKXNlQIid3YbyUyqrf4rTWkwMaFKQqe5Pnu0xv+bGKJ0Qmg8l2xGl+GKjGiEe+XzEIlZ5smjMeDEpabsw9XGNfmMf0ICma1EZi',
    'xrzDCnTGZak6pWaU9tQP6Dv6yXhwZg1haSHD4I4bY6VCZmGzNmOKYoQpDbYF8G9UJ1d1t+NQcTAEpIMe3X/Iq5JrdUWS2e3soVSH3jCsZJ',
    'RLscxUKF+4m7nKt3hUBdu6ByuwA6NQHgiiuvAyosSNQNQZJs+ytDI7MbS67/fyIgwX5tFXvRiqjXz84ebOIoBKb9M6+y6R0VI7rVjBrfJy',
    '22Cxzq3vNg7pckLT2NRR1YtOb86lObhotB60Y73RoxSaXOmue+mP97o30rOzyyOYmPrjvQ0cs7/VYMP5pmoYngxbEtn2e5e2wevYXZEALd',
    'dhHQpZNeytxv+aIX/raPLorzty75Q1X2Be3oimoJxYf/AYBaIxD3MkRl5We808YRt+FSYobcpKKVtcVIONq4/HpcNTXHbzlx2/WeWj76KY',
    'b/FDoF9uBynZkN6UPjKiLp/0noP0wKJisYaf3bSszaWA/FRO9tu+JXZUbV4QNhL13TS2oP1L0Ravbloo8tfRM69DcaNO0pWu3326N7R66m',
    'kHDMtI9m2Xs5aR7ERTjmV0YYHHFefm75pMfktdNWN4/RC3uOutfLx7iV/mJBoP4rdjGbeY9YX6vXessXJ44nuv+HCObQqNyVAPO7XptKkm',
    'o0lYzQZKwoEVQpTiaq1emKx/rs+486DKHmFGOjY1CMh+KigeP+ij0LezMj4pepemZN6dM8+/br/6DAa7Po2rdN+WKe7sr+T+69IWLb7ygv',
    'tdz2ldGAdB9FQX3ux3uHj55/url37sh+EeTiioyloIZMKDEQCoyei5ZOexPLru83yLt1Fxe2/e+dKeseIP7+h379KUhrbWbtSvw/x4W69H',
    '8MK4epR1MIRU6+rU8LCZBM3FBZ6tbqWM9sJLF3KuPhi0H4NuTvFbbHNG3VqwuLVrCwowsApcOapGjFwwJljfnHd12iHgW+Z14EL2yJ0GV8',
    'Mez3Hn0sqHO7osLx6gvx27eknUlmfEMH/vhcySpTcUaCtpMRKwUK/BKccOHOMR0dT/Kd8xPAV5M7+8KCmXYfhuzRRrU//yDnpw0iLkLAnQ',
    'zew3w5xh9SerlhczoT6Wz169rFjsUMWmb/jXW1of5YvG2tmtV0eb0QFnJsUzuexDgFnTtODBUiZty8H9yVzbAVt1otsrA7A14cfvivIQKb',
    'OTd699qhwlZGEKX0bKFQllGsZNx6O/ece60SUlse2YC/1ugSdtJUNWi+7yUT/Kvl7qmDoeQFsye9zEAIhaUowpQRY869qsl8DJNHU4Bdu+',
    'tIFhcgSXfV2BGDZbwzA0FwJ9xub4V+rhh00Z2rp8jnCaDsLmt1nIdaKnw7WcfW9lspo1t9JKJmunPexOlWxpE+JI8ohLC+Ba4UEqsjw9SC',
    'zut2ByPINti/z9EwB8wep2tkeuztytx58xasSo/fr406MRc0KCLcLOzcdu5JlWj9T8FwO38ye6Q5tcB5jcZ0dC0qKC8vur+yEat6K3wtpp',
    'IyaiTVhyHU7wpNr4EExRPBoI5sgj7yKRzlFEsBQIrXR9/digICFTZs3JcV6acdHxtF2qa8mUmtehMvM+NboVw/dlkWJ7HOJCn+ttb3v8Yr',
    'amreOrWXVzU0AzrX/Fh1J7SMS/qLkepxJ+GAkh+k1aicEL9khXB/mLDvCe5OVU95IHrLY548yCbLYa+ePRR/svb3ex7o6OPrao6vmbz5m2',
    'YnGJ1mcG6070T53UOcY7a1PVCI8WnA1Kh/veaFw7wOQha8DiLDFsGQWhnvcr1ibb0r89PYZffFrzV2np+1m9jkBvDbW0S3n0X62rnmgrZB',
    'PaX5n82hniI6Em3eiYrvpgirYV5td3oGcDa11B2D8FhjuvUHiB6+p+GUpjJQyPyC9wWb7kEWHTzly6ytJATY0f1IiBrU+iveIqPMSSvUqv',
    'yUV93BZ+38zo3Mmy6w9VfljuuW2eHc97q5Kt7NO5izm2d3qVS4ZT+B7jlki0GnRXxciDTQ1uVEvs43C3BlJmprL7eR++48c9DNDbWn765b',
    'NM17Dq5988dXE3veexdxYs3C8+Bhq7ko+x0na8wrt1gSA1vq6DL3JbqN0D+p29ByqE4KMzizPwau+JX3TLq4fKrKAznddjRwGdEg7deSfN',
    'D0jn6LxvuDnI52qILdXXzeGusVpUEW5i4/9YZVynO24S13rwSsLHlp/fzHv6XNFvkqWbUgP3BP9N24roaUPof+GeB6svlVbZHjzaUVUC//',
    'Kui0EFjSfn4yFT94Rn+wFo2fXqWoPQDQbfxr5C5yeBA4pK/ZkZr5f38iaYHdu1raK1xV+6d/I2nME4LbqetCrkUXpUeHDSlEnrpkqDpeDJ',
    'niVKNdzoFZNWR5g8ZoI+vnewONQZ7D7VUbxDhziyc8/gAX4pDruoBf+zp4tDaxMnMgeYmK8+KOS2cog/IZ7r/UHPbOxMt97wLunQWzPdcA',
    'WtWhl7dAFSWqr/ae95INPTP2vSlzy94NUJ0KrZmPbRiLRzGIrhBMCrZ6xLnvX2jgPcNoujuNUzLJkXi7z5WVIEdBiXaPTFB0GMGWv/Mtjw',
    'WXscrxTvwlBHaPVo0jy8WnBrNOOQre7YBcWzQKr4zqwz2CrxSV6jHYu5ppLw6YSfjZ6vzK75OkvbHyWyUdl3uhtf5N63MlJzHNXN3Fpw3G',
    'JCoMkR1cxHL5/y9lxaSrVw9TuIVqJfugCpLqhA2ayR7tLBk/gZGHYXA+p+wzMm4QsASDXDgmFRO0ijtqVTJ9pyA4GIuElFsZ2ubCmzoWdn',
    '6+wwTdPE2LDWizKhRAj50TLMYdgw7uqujthAWGP8SmIsUv77fKq8/Tl3mpubGzP62T86heH791N6B/zr7TWYsZwxMftPF+DQKc4G4jn5d8',
    'Y/14BEvvLPDky7mck8EiXshOIDB2QGWGbtX+15ER63pfyt9TBz+2uIprnni6HW0CIo5VfLd3wO3cx4Jxch9vOZSr4t3FViuwKv5i+uwJUd',
    'FRiRXS0YSrucuJX0w6j1P35/fqKLQOBEkwBbUd0iw6lgyT5zsnyabId2xNfO1HCbpFcmXbKqEz7REWKZ5ZIn6GfnV9hFkr0DC6EmX8aEJU',
    'V7rp+fh1DweOj+ILH5lSHWHx3NrjF/LsahjcHqIRdTfBWkYaNzg/NU3KOZCw8pRfLTjwW4nKFbZqN5OI4j4i6PYmOMOk1y7u9TUTI/mp35',
    'ov538LinkFRzxjY77a11cy6K2yDAbCCYQFpil1u11IBX4k/qwYo9XBQ0YsbOYca2nTEkailiLqkDOD5Tp//XTwSBwlsPLy9fZO7u4euM//',
    'd2OZIln2gDFKD+/fmh/uOU/3jW/t95IkZCLxJ97N2Q+Rmi2xpPuv92GpUvzRrq/89XwhFPJFBldHQnEP/5Yu1cZtL6t2gvD7yLPTLBeuD/',
    'J9kLgXn92sNuZ7y7z+YOweuiJ+2bpsgz3sDeE+/uSH0HLezh4umETDAEj38dKoFfXxfB+zg60YjAftHHHbs+Rw0SiA7uVGMQiAQ8zTtnPL',
    'yV7f+b2GiA2bgq9afuSMBTBQZ0EATtQF6jR0Yhbb61TWNOKjEgK0w8zBZfUw2QehJa7zoFCcQ1RW2erYooaA0cyB3O0axv7K2NU8jeZRrZ',
    'qOseCF1AyHNjNEfIdWPdf2NOHc021tw23nWkyovQRYSoQDyxMVKNdnJjpJ5ns7F+eeNs6prtxprHBp1BKGhj/8rGPnHjHZONecDGudT9cz',
    'R3on5nujHeQegsQmoI8RKI57xo9CCLkDDhvDee+uDj5e6+DmqAguE1rTmc9wZ/dmi1Zn8RT6Ra8ZSHI3HTmjhaaCFw9LH39nanhZesyzp+',
    'JZ4SvbzW4GO/9vEaDIzsfZ1UlfYo7FGQV/wvgQXZZ3MaAAA=',
  ];
  await writeFile(join(dir, name), gunzipSync(Buffer.from(data.join(''), 'base64')));
  const late = { startUs: 1_705_000, endUs: 1_855_000 };
  const early = { startUs: 0, endUs: 150_000 };
  const sounds = [{ name, ...late, atUs: 0 }];
  const added = await sidesOf(await played('silent.mp4', { parts: [early] }, { sounds }));
  for (const [wave, own, other] of [[added[0], 506, 863], [added[1], 863, 506]]) {
    const here = tone(wave, own, 0.025), there = tone(wave, other, 0.025);
    assert.ok(here > 0.06 && there < 0.03, `${own} Hz at ${here}, ${other} Hz at ${there}`);
  }

  // A later header cannot apply to the beginning when we go back to it.
  await ffmpeg('-f', 'lavfi', '-i', 'color=s=160x90:r=25:d=2.4', '-i', join(dir, name), '-c:v', 'mpeg4', '-bf', '0',
    '-g', '1', '-c:a', 'copy', join(dir, 'stereo.mp4'));
  const play = async (parts) => sidesOf(await played('stereo.mp4', { parts }, {}, 'ffmpeg'));
  const whole = await play([early]);
  const again = await play([late, early]);
  for (let side = 0; side < 2; side++) {
    // Compare the middle 100 ms, clear of either fade.
    assert.deepEqual(again[side].slice(8400, 13200), whole[side].slice(1200, 6000));
  }
});

test('an added AAC track starts at full volume even on a packet boundary', async () => {
  const name = 'overlap.m4a';
  await ffmpeg('-f', 'lavfi', '-i', 'sine=frequency=1000:sample_rate=48000:duration=1', '-c:a', 'aac', join(dir, name));
  const sounds = [{ name, startUs: 512_000, endUs: 812_000, atUs: 0 }]; // 24 AAC frames
  const edit = { parts: [{ startUs: 0, endUs: 300_000 }] };
  const [left] = await sidesOf(await played('silent.mp4', edit, { sounds }));
  const power = (at) => left.slice(at, at + 240).reduce((sum, v) => sum + v * v, 0);
  const later = power(4800);
  assert.ok(later > 0 && power(0) > 0.8 * later, 'the first 5 ms lost the overlap of the previous packet');
});

test('sounds laid under a video play as they are exported, whoever does the pictures', async () => {
  await music();
  const edit = { parts: [{ startUs: 0, endUs: S }, { startUs: S, endUs: 5 * S, speed: 2 }], volume: 0.5, fadeOutUs: 0.5 * S }; // 3 s
  const sounds = [
    { name: 'music.wav', startUs: 1.5 * S, endUs: 3.5 * S, atUs: 0.5 * S, volume: 0.8, fadeInUs: 0.5 * S }, // 0.5 to 2.5 s
    { name: 'one-side.m4a', atUs: 2 * S, volume: 0.4 }, // cut where the video ends
    { name: 'music.wav', atUs: 9 * S }, // never heard
  ];
  const ways = [
    await exported('mpeg4.mp4', 'mixed.mp4', edit, { sounds }), await exported('mpeg4.mp4', 'mixed-ffmpeg.mp4', edit, { sounds }, 'ffmpeg'),
    await played('mpeg4.mp4', edit, { sounds }), await played('mpeg4.mp4', edit, { sounds }, 'ffmpeg'),
  ];
  for (const r of ways.slice(0, 2)) {
    assert.deepEqual([r.audio.codec_name, r.audio.sample_rate, r.audio.channels, r.video.nb_read_frames], ['aac', '48000', 2, '75']);
    assert.ok(Math.abs(r.seconds - 3) < 0.06, `${r.seconds} s`);
  }
  for (const r of ways.slice(2)) assert.deepEqual([r.how, r.gaps, r.sound.length], ['ended', 0, Buffer.alloc(3 * 48000 * 4).toString('base64').length]);
  for (const [i, r] of ways.entries()) {
    const [left, right] = await sidesOf(r);
    for (const [wave, hz, at, is] of [
      [left, 1000, 0.3, 0], [left, 1000, 0.7, 0.1], [left, 1000, 0.89, 0.176], [left, 3000, 1.2, 0.2], [left, 3000, 2.3, 0.2], [left, 3000, 2.52, 0], [left, 1000, 1.2, 0],
      [right, 1500, 0.3, 0], [right, 1500, 0.7, 0.1], [right, 1500, 1.5, 0.2], [right, 1500, 2.52, 0], // the fade of the video begins at 2.5 s
      [left, 2000, 1.85, 0], [left, 2000, 2.2, 0.1], [right, 2000, 2.2, 0.1], [left, 2000, 2.7, 0.05], [right, 2000, 2.7, 0.05],
      [left, 300, 0.3, 0.2], [right, 300, 0.3, 0.2], // the video's own
    ]) {
      const loud = tone(wave, hz, at);
      assert.ok(Math.abs(loud - is) < 0.02, `way ${i}: ${hz} Hz is ${loud} loud at ${at} s, not ${is}`);
    }
  }
  // To the sample, but for what the encoder changes.
  const [[file], [heard]] = [await sidesOf(ways[0]), await sidesOf(ways[2])];
  let off = 0;
  for (let i = 4800; i < 3 * 48000 - 4800; i++) off += (file[i] - heard[i]) ** 2;
  off = Math.sqrt(off / (3 * 48000));
  assert.ok(off < 0.01, `${off} apart`);
});

test('sounds go on where the video has none, where its own ends or has a hole, and from where the playing begins', async () => {
  await music();
  const under = { sounds: [{ name: 'one-side.m4a' }] };
  const edit = (seconds) => ({ parts: [{ startUs: 0, endUs: seconds * S }] });
  for (const [name, seconds] of [['silent.mp4', 2], ['short-sound.mp4', 3], ['hole.mkv', 5.5], ['tone.wav', 2]]) {
    for (const r of [await exported(name, `under-${name}.mp4`, edit(seconds), under), await played(name, edit(seconds), under)]) {
      const [left, right] = await sidesOf(r);
      const until = Math.min(seconds, 5) - 0.1;
      for (let at = 0.05; at < until; at += 0.1) for (const side of [left, right]) assert.ok(Math.abs(tone(side, 2000, at) - 0.25) < 0.02, `${name}: ${tone(side, 2000, at)} at ${at} s`);
      if (r.path) assert.ok(Math.abs(r.seconds - seconds) < 0.06, `${name}: ${r.seconds} s`);
      else assert.deepEqual([r.how, r.gaps, r.late], ['ended', 0, false], name);
    }
  }
  const late = await played('silent.mp4', edit(2), { fromUs: S, sounds: [{ name: 'music.wav', atUs: 0.5 * S }] }); // 0.5 s into it
  const [left] = await sidesOf(late);
  assert.equal(left.length, 48000);
  assert.ok(Math.abs(tone(left, 1000, 0) - 0.25) < 0.02 && Math.abs(tone(left, 1000, 0.85) - 0.25) < 0.02);
});

test('what is too loud together does not clip: the same in playing and in the file, whatever the sound under it is', async () => {
  const at = (name) => join(dir, name);
  const loud = (hz) => `aevalsrc=0.95*sin(2*PI*t*${hz})`;
  await Promise.all([
    ffmpeg('-f', 'lavfi', '-i', `${loud(1000)}|0.95*sin(2*PI*t*1500):s=48000:d=9`, at('loud-longer.wav')),
    ffmpeg('-f', 'lavfi', '-i', `${loud(1000)}:s=44100:d=2`, at('loud-shorter.wav')), // one channel, another rate
  ]);
  const peak = (wave, from = 0, until = wave.length / 48000) => {
    let most = 0;
    for (let i = Math.round(from * 48000); i < Math.round(until * 48000); i++) most = Math.max(most, Math.abs(wave[i]));
    return most;
  };
  for (const name of ['loud-longer.wav', 'loud-shorter.wav']) {
    const under = { sounds: [{ name, volume: 1.54 }] }; // together 0.95 + 1.46 = 2.41, 7.7 dB too loud
    for (const r of [await played('loud.mp4', {}, under), await exported('loud.mp4', `${name}.mp4`, {}, under)]) {
      const what = `${name}, ${r.path ? 'the file' : 'played'}`;
      for (const side of await sidesOf(r)) {
        const most = peak(side);
        console.log(`# ${what}: peak ${most.toFixed(3)}, ${(20 * Math.log10(most)).toFixed(1)} dB`);
        // Exactly -3 dB; an encoder adds up to that much of its own.
        assert.ok(most > 0.65 && most < (r.path ? 1 : 0.708), `${what}: ${most}`);
        // Turned down, not cut off: a clipped wave has the third harmonic of what is loudest.
        for (const hz of [900, 3000, 4500]) assert.ok(tone(side, hz, 1) < 0.01, `${what}: ${tone(side, hz, 1)} of ${hz} Hz`);
        if (name === 'loud-shorter.wav') assert.ok(Math.abs(peak(side, 3.4, 3.8) - 0.708) < 0.05, `${what}: ${peak(side, 3.4, 3.8)} after it`);
      }
    }
  }
});

test('a video that is made too loud does not clip either, with nothing under it, and has its pictures encoded for that', async () => {
  const one = [{ startUs: 0, endUs: 2 * S }, { startUs: 2 * S, endUs: 4 * S, volume: 2 }];
  for (const [i, edit] of [{ volume: 2 }, { parts: one }].entries()) {
    const file = await exported('loud.mp4', `louder-${i}.mp4`, edit);
    assert.deepEqual([file.copied, file.audio.sample_rate, file.audio.channels], [false, '48000', 2]);
    for (const r of [await played('loud.mp4', edit), file]) {
      for (const side of await sidesOf(r)) {
        const most = side.subarray(3 * 48000).reduce((max, x) => Math.max(max, Math.abs(x)), 0);
        const what = `${i}, ${r.path ? 'the file' : 'played'}`;
        console.log(`# at 200 %, ${what}: peak ${most.toFixed(3)}`);
        assert.ok(most > 0.65 && most < (r.path ? 1 : 0.708), `${what}: ${most}`);
        for (const hz of [900, 1500]) assert.ok(tone(side, hz, 3) < 0.01, `${what}: ${tone(side, hz, 3)} of ${hz} Hz`);
      }
    }
  }
});

test('a sound that cannot be is refused, and one that is gone is told apart from the video', async () => {
  const r = await page.run(async () => {
    const [video, silent, sound] = [await load('mpeg4.mp4'), await load('silent.mp4'), await load('tone.wav')];
    const why = async (...sounds) => {
      const said = [];
      for (const work of [() => video.export({}, { sounds }), () => video.play({}, { sounds }).done, () => video.plan({}, { sounds })]) {
        said.push(await Promise.resolve().then(work).then(() => 'none', (error) => `${error.reason} ${error.sound}`));
      }
      return [...new Set(said)].join();
    };
    const good = { media: sound };
    const out = [
      await why(good, {}), await why({ media: silent }), await why({ ...good, volume: 13 }), await why({ ...good, startUs: 11e6 }), await why({ ...good, speed: 2 }), await why(null), await why(good, null),
    ];
    const plans = [await silent.plan(), await silent.plan({}, { sounds: [good] })];
    out.push(plans[1].bytes - plans[0].bytes === 40_000); // 2 s of 160 kbit/s
    sound.blob = new Blob(['This is no sound any more.']);
    out.push(await why({ ...good, atUs: 1e6 }));
    await sound.close();
    out.push(await why({ ...good, volume: 13 }));
    for (const media of [video, silent]) await media.close();
    out.push(await why({ ...good, volume: 13 }));
    return out;
  });
  assert.deepEqual(r.slice(0, 8), ['bad-edit 1', 'no-sound 0', 'bad-edit 0', 'bad-edit 0', 'bad-edit 0', 'bad-edit 0', 'bad-edit 1', true]);
  assert.equal(r[8].split(',')[0], 'not-a-video 0');
  assert.deepEqual(r.slice(9), ['closed 0', 'closed undefined']);
});

test('images lie on an export where and as long as they are to, whoever encodes it', async () => {
  const [W, H] = [640, 360];
  const edit = { parts: [{ startUs: 0, endUs: 2 * S }], fadeOutUs: 0.4 * S };
  const boxes = [ // [left, top, width, height], colour, alpha, from, until
    [[101, 51, 121, 61], [255, 255, 255], 1, 0.4, 1.2], [[300, 200, 100, 80], [230, 30, 60], 0.5, 0, 9], [[-20, 300, 100, 100], [20, 90, 220], 1, 0.4, 1.2],
  ];
  const overlays = boxes.map(([[x, y, w, h], colour, alpha, from, until], i) => ({
    file: i > 0, pixels: [w, h], colour: `rgb(${colour.join(' ')} / ${alpha})`, x: x / W, y: y / H, width: w / W, height: h / H, fromUs: from * S, untilUs: until * S,
  }));
  for (const by of ['browser', 'ffmpeg']) {
    const how = { videoBitRate: 2e7 };
    const plain = await exported('lossless.mkv', `bare-${by}.mp4`, edit, how, by);
    const r = await exported('lossless.mkv', `titled-${by}.mp4`, edit, { ...how, overlays }, by);
    assert.deepEqual([r.video.width, r.video.height, r.video.nb_read_frames], [W, H, plain.video.nb_read_frames]);
    for (const t of [0.2, 0.36, 0.4, 0.8, 1.16, 1.2, 1.96]) {
      const [below, is] = [await still(plain.path, t), await still(r.path, t)];
      const inside = ([x, y, w, h], px, py, by = 0) => px >= x + by && px < x + w - by && py >= y + by && py < y + h - by;
      const seen = boxes.filter(([, , , from, until]) => t >= from && t < until);
      const off = [...boxes.map(() => [0, 0]), [0, 0]]; // of each box, and of all the rest
      for (let y = 0, i = 0; y < H; y++) {
        for (let x = 0; x < W; x++, i += 3) {
          const at = seen.find(([box]) => inside(box, x, y));
          // Colours are of four pixels and more: near an edge, and near the dot, they are those of both sides.
          if (boxes.some(([box]) => inside(box, x, y, -4) && !inside(box, x, y, 4))) continue;
          if (at && Math.abs(x - at[0][0] - at[0][2] / 2) < 10 && Math.abs(y - at[0][1] - at[0][3] / 2) < 10) continue;
          const sum = off[at ? boxes.indexOf(at) : boxes.length];
          for (let c = 0; c < 3; c++) sum[0] += Math.abs(is[i + c] - (at ? below[i + c] * (1 - at[2]) + at[1][c] * at[2] : below[i + c]));
          sum[1] += 3;
        }
      }
      for (const [i, [sum, n]] of off.entries()) if (n > 0) assert.ok(sum / n < 3, `${by}, ${t} s, box ${i}: ${sum / n} off`);
      for (const [[x, y, w, h], , alpha] of seen) {
        const at = (Math.floor(y + h / 2) * W + Math.floor(x + w / 2)) * 3;
        if (alpha === 1) assert.ok(is[at] < 30 && is[at + 1] < 30 && is[at + 2] < 40, `${by}, ${t} s: no dot at ${x}, ${y}`);
      }
    }
  }
});

test('of images in the same place the one given last is on top, whichever begins first', async () => {
  const [W, H] = [640, 360];
  const edit = { parts: [{ startUs: 0, endUs: 2 * S }] };
  const colours = { red: [230, 30, 60], green: [30, 160, 60], blue: [20, 90, 220], white: [250, 250, 250] };
  const overlays = [['red', 1, 9], ['green', 0.4, 1.6], ['blue', 0, 1.2], ['white', 0.8, 1]].map(([name, from, until]) => ({
    pixels: [200, 120], colour: `rgb(${colours[name].join(' ')})`, x: 100 / W, y: 100 / H, width: 200 / W, height: 120 / H, fromUs: from * S, untilUs: until * S,
  }));
  for (const by of ['browser', 'ffmpeg']) {
    const r = await exported('lossless.mkv', `heaped-${by}.mp4`, edit, { videoBitRate: 2e7, overlays }, by);
    const top = [];
    for (const t of [0.2, 0.6, 0.88, 1.08, 1.4, 1.8]) {
      const is = (await still(r.path, t)).subarray((130 * W + 130) * 3);
      const far = ([, colour]) => colour.reduce((sum, c, i) => sum + Math.abs(c - is[i]), 0);
      top.push(Object.entries(colours).sort((a, b) => far(a) - far(b))[0][0]);
    }
    assert.deepEqual(top, ['blue', 'blue', 'white', 'blue', 'green', 'red'], by);
  }
});

test('an image is seen from when it begins until it ends, whatever was given before it', async () => {
  const [W, H] = [640, 360];
  // (one that comes late, two runs that begin in turn, some at the same moment, and one before all of them)
  const times = [[1.6, 1.9], [0.2, 0.5], [0.4, 1.2], [0.6, 0.7], [1.3, 1.7], [0.1, 0.3], [0.4, 0.6], [0.4, 0.9], [0.9, 1.1], [1.6, 1.8], [0, 0.2], [0.5, 1.5]];
  const of = (colour, [from, until], [x, y, width, height]) => ({
    pixels: [width, height], colour, x: x / W, y: y / H, width: width / W, height: height / H, fromUs: Math.round(from * S), untilUs: Math.round(until * S),
  });
  const at = (i) => [40 + (i % 4) * 160, 40 + Math.floor(i / 4) * 120];
  const overlays = [of('black', [0, 2], [0, 0, W, H]), ...times.map((time, i) => of('white', time, [...at(i), 40, 40]))];
  const r = await exported('lossless.mkv', 'in-turn.mp4', { parts: [{ startUs: 0, endUs: 2 * S }] }, { videoBitRate: 1e7, overlays }, 'ffmpeg');
  for (let t = 0.05; t < 2; t += 0.1) {
    const seen = await still(r.path, t);
    const is = times.map((_, i) => seen[((at(i)[1] + 10) * W + at(i)[0] + 10) * 3] > 128); // (in its middle is a black dot)
    assert.deepEqual(is, times.map(([from, until]) => from <= t && t < until), t.toFixed(2));
  }
});

test('an image that cannot be is refused, and the page keeps those it gave', async () => {
  const r = await page.run(async () => {
    const [video, sound] = [await load('mpeg4.mp4'), await load('tone.wav')];
    const good = await painted({ pixels: [20, 20], colour: 'red' });
    const asked = (media, ...overlays) => why(async () => (await media.export({ parts: [{ startUs: 0, endUs: 0.2e6 }] }, { overlays })).release());
    const out = [
      await asked(video, good), await asked(video, { ...good, x: 3 }), await asked(video, good, good), good.image.width,
      await asked(video, {}), await asked(video, { ...good, width: 0 }), await asked(video, { ...good, x: NaN }), await asked(video, { ...good, untilUs: 0 }),
      await asked(video, { ...good, turn: 1 }), await asked(sound, good),
    ];
    good.image.close();
    out.push(await asked(video, good), await asked(video, { ...good, image: new Blob(['not an image']) }), await asked(video, { ...good, image: new Blob() }));
    for (const media of [video, sound]) await media.close();
    return out;
  });
  assert.deepEqual(r, ['none', 'none', 'none', 20, 'bad-edit', 'bad-edit', 'bad-edit', 'bad-edit', 'bad-edit', 'no-picture', 'bad-edit', 'bad-edit', 'bad-edit']);
});

test('captions of hours are laid on one after the other, and take the room of the few that are seen', async () => {
  const [W, H, N] = [640, 360, 1500];
  const edit = { parts: [{ startUs: 0, endUs: 2 * S }] };
  // Each is as wide as the picture, takes 163 KB ready to be laid on, and is there as long as a picture is, so that each
  // is seen once, on those before it; every other one is red.
  const overlays = Array.from({ length: N }, (_, i) => ({
    file: true, pixels: [W, 60], colour: i % 2 ? 'rgb(230 30 60)' : 'rgb(20 90 220)', x: 0, y: 200 / H, width: 1, height: 60 / H,
    fromUs: Math.round((i * 2 * S) / N), untilUs: Math.round((i * 2 * S) / N) + S / 25,
  }));
  const how = { videoBitRate: 2e7 };
  const plain = await exported('lossless.mkv', 'uncaptioned.mp4', edit, how, 'ffmpeg');
  const r = await exported('lossless.mkv', 'captioned.mp4', edit, { ...how, overlays }, 'ffmpeg');
  assert.equal(r.video.nb_read_frames, plain.video.nb_read_frames);
  const more = r.memoryBytes - plain.memoryBytes;
  assert.ok(more < 24e6, `${(more / 1e6).toFixed(1)} MB more for ${N} images`);
  for (const t of [0.2, 1, 1.8]) {
    const [below, is] = [await still(plain.path, t), await still(r.path, t)];
    const at = (x, y) => (y * W + x) * 3;
    const [red, , blue] = is.subarray(at(100, 230), at(100, 230) + 3);
    const nth = Math.floor((t * N) / 2 + 1e-6);
    assert.equal(red > blue, nth % 2 === 1, `${t} s: ${red}, ${blue}`);
    let off = 0;
    for (let x = 0; x < W; x++) off += Math.abs(is[at(x, 100)] - below[at(x, 100)]);
    assert.ok(off / W < 3, `${t} s: ${off / W} off where nothing lies`);
  }
});

test('sizes that are odd are refused, and pictures for a job that takes none', async () => {
  const r = await withFfmpeg('mpeg4.mp4', (ff, blob, config, code) => {
    const sized = (width, height, more) => code(() => ff.openJob(blob, null, { ...config, width, height, ...more }).close());
    const pushes = (more) => {
      const job = ff.openJob(blob, null, { ...config, ...more });
      const out = [code(() => job.frame('nv12', 64, 64)), code(() => job.push(0, 4e4, 1, false, 2, 2)), code(() => job.step()) >= 0];
      job.close();
      return out;
    };
    return {
      odd: [sized(63, 64), sized(64, 63), sized(63, 63), sized(63, 64, { decodeOutside: true })],
      even: [sized(64, 64), sized(64, 64, { decodeOutside: true })],
      soundAlone: pushes({ video: false, audio: true, decodeOutside: true }),
      decodesItself: pushes({}),
      outside: pushes({ decodeOutside: true }),
      early: (() => {
        const job = ff.openJob(blob, null, { ...config, decodeOutside: true });
        const out = [code(() => job.push(0, 4e4, 1, false, 2, 2)), code(() => job.frame('nv12', 64, 64)), code(() => job.push(0, 4e4, 1, false, 2, 2))];
        job.close();
        return out;
      })(),
    };
  });
  const BAD = -10003;
  assert.deepEqual(r.odd, [BAD, BAD, BAD, BAD]);
  assert.deepEqual(r.even, [0, 0]);
  assert.deepEqual([r.soundAlone, r.decodesItself], [[BAD, BAD, true], [BAD, BAD, true]]); // and the job goes on
  assert.equal(r.outside[1], 0);
  assert.equal(r.early[0], BAD); // no picture was filled in
  assert.equal(r.early[2], 0);
});

test('where the tone loses its middle it goes on without a click', async () => {
  const parts = [{ startUs: 0, endUs: 1.0012 * S }, { startUs: 5.0031 * S, endUs: 6.0031 * S }, { startUs: 6.0031 * S, endUs: 7 * S }];
  const r = await exported('tone.wav', 'seam.mp4', { parts });
  const wave = await waveOf(r.path);
  assert.ok(Math.abs(r.seconds - 2.9981) < 0.03, `${r.seconds} s`);
  const bend = (from, to) => {
    let most = 0;
    for (let i = Math.round(from * 48000); i < to * 48000; i++) most = Math.max(most, Math.abs(wave[i] - 2 * wave[i - 1] + wave[i - 2]));
    return most;
  };
  assert.ok(bend(0.9, 1.1) < 0.01, `a click of ${bend(0.9, 1.1)}`);
  // The next two parts follow each other in the file: nothing is done there.
  const loudest = (from, to) => wave.subarray(from * 48000, to * 48000).reduce((most, x) => Math.max(most, Math.abs(x)), 0);
  assert.ok(bend(1.9, 2.1) < 0.001 && loudest(1.998, 2.0045) > 0.39, `${bend(1.9, 2.1)}, ${loudest(1.998, 2.0045)}`);
});

/** Pieces of a transport stream, one after the other, as `name`. */
const joined = async (name, pieces) => {
  let at = 0;
  const all = [];
  for (const { seconds, args } of pieces) {
    all.push((await ffmpeg(...args, '-output_ts_offset', String(at), '-f', 'mpegts', '-')).stdout);
    at += seconds;
  }
  await writeFile(join(dir, name), Buffer.concat(all));
};

for (const by of ['browser', 'ffmpeg']) {
  test(`pictures that change their size on the way, by ${by}`, async () => {
    const edits = [{ rotate: 1 }, { flip: true }, { zoom: 2, center: { x: 0.2, y: 0.8 } }, { rotate: 3, tilt: 8, look: 'film' }];
    const at = (name) => join(dir, name);
    await exported('mpeg4.mp4', `large-${by}.mp4`, { parts: [{ startUs: 0, endUs: 2 * S }] });
    await exported('mpeg4.mp4', `little-${by}.mp4`, { parts: [{ startUs: 2 * S, endUs: 4 * S }] }, { shortSide: 180 });
    await joined(`sizes-${by}.ts`, ['large', 'little'].map((name) => ({ seconds: 2, args: ['-i', at(`${name}-${by}.mp4`), '-an', '-c', 'copy'] })));
    for (const [i, edit] of edits.entries()) {
      const parts = [{ startUs: 0, endUs: 3.8 * S }];
      const r = await exported(`sizes-${by}.ts`, `sizes-${by}-${i}.mp4`, { ...edit, parts }, {}, by);
      const whole = await exported('mpeg4.mp4', `sizes-whole-${by}-${i}.mp4`, { ...edit, parts });
      assert.deepEqual([r.decodedBy, r.fellBack, r.video.width, r.video.nb_read_frames], [by, null, whole.video.width, '95']);
      for (const t of [1, 3]) {
        const off = difference(await still(r.path, t), await still(whole.path, t), 3);
        assert.ok(off < 12, `${JSON.stringify(edit)} at ${t} s: the pictures differ by ${off}`);
      }
    }
    const r = await played(`sizes-${by}.ts`, { ...edits[0], parts: [{ startUs: 1.5 * S, endUs: 2.5 * S }] }, { maxHeight: 320 }, by);
    assert.equal(r.how, 'ended');
    assert.ok(r.at.at(-1) > 0.6 * S, `${r.at}`);
  });
}

test('sound that changes its channels and its rate on the way', async () => {
  const piece = (hz, channels, rate) => ({ seconds: 2, args: ['-f', 'lavfi', '-i', `aevalsrc=${Array(channels).fill(`0.4*sin(2*PI*${hz}*t)`).join('|')}:s=${rate}:d=2`, '-c:a', 'mp2'] });
  await joined('sounds.ts', [piece(400, 2, 48000), piece(600, 1, 48000), piece(900, 1, 44100), piece(1300, 2, 48000)]);
  await joined('sounds-from-one.ts', [piece(400, 1, 44100), piece(600, 2, 48000), piece(900, 2, 44100), piece(1300, 1, 44100)]);
  const listen = (wave, tones, where) => {
    for (const [from, to, hz] of tones) {
      const heard = wave.subarray(from * 48000, to * 48000);
      let crossings = 0;
      for (let i = 1; i < heard.length; i++) if (heard[i - 1] < 0 && heard[i] >= 0) crossings++;
      const loud = Math.sqrt((2 * heard.reduce((sum, x) => sum + x * x, 0)) / heard.length);
      assert.ok(Math.abs(crossings / (to - from) - hz) < hz * 0.03, `${where}, ${from}..${to} s: ${crossings / (to - from)} Hz instead of ${hz}`);
      assert.ok(loud > 0.24 && loud < 0.6, `${where}, ${from}..${to} s: ${loud} loud`);
    }
  };
  const straight = [[0.2, 1.8, 400], [2.2, 3.8, 600], [4.2, 5.8, 900], [6.2, 7.6, 1300]];
  const cut = { parts: [{ startUs: S, endUs: 5 * S, speed: 2 }, { startUs: 6.5 * S, endUs: 7.5 * S }, { startUs: 2.5 * S, endUs: 3.5 * S }] };
  for (const name of ['sounds.ts', 'sounds-from-one.ts']) {
    const resampled = async (path) => {
      const { stdout } = await ffmpeg('-i', path, '-af', 'pan=mono|c0=c0', '-ar', '48000', '-f', 'f32le', '-');
      return new Float32Array(stdout.buffer.slice(stdout.byteOffset, stdout.byteOffset + stdout.length));
    };
    const whole = await exported(name, `${name}.mp4`, {});
    assert.ok(Math.abs(whole.seconds - 8) < 0.15, `${whole.seconds} s`);
    listen(await resampled(whole.path), straight, name);
    const parts = await exported(name, `${name}-cut.mp4`, cut);
    assert.ok(Math.abs(parts.seconds - 4) < 0.06, `${parts.seconds} s`);
    listen(await resampled(parts.path), [[0.1, 0.4, 400], [0.6, 1.4, 600], [1.6, 1.9, 900], [2.1, 2.9, 1300], [3.1, 3.9, 600]], `${name}, cut`);
    const r = await played(name, { parts: [{ startUs: 1.5 * S, endUs: 2.5 * S }] });
    assert.equal(r.how, 'ended');
    const bytes = Buffer.from(r.sound, 'base64');
    listen(new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.length)), [[0.1, 0.4, 400], [0.6, 0.9, 600]], `${name}, played`);
  }
});

/** A copy of `mpeg4.mp4` as `name`, changed by `work(bytes, packets, sizeAt)`: its packets, and where the size of one is in the file. */
const hurt = async (name, type, work) => {
  const path = join(dir, 'mpeg4.mp4');
  const file = await readFile(path);
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', type, '-show_entries', 'packet=pos,size', '-of', 'json', path], { maxBuffer: 1 << 26 });
  const packets = JSON.parse(stdout).packets.map(({ pos, size }) => ({ pos: Number(pos), size: Number(size) }));
  // The picture is the first track, the sound the second.
  const table = file.indexOf('stsz', type === 'v' ? 0 : file.indexOf('stsz') + 4);
  assert.equal(file.readUInt32BE(table + 12), packets.length);
  work(file, packets, (i) => table + 16 + i * 4);
  await writeFile(join(dir, name), file);
};

test('a damaged packet costs its own picture or sound and no more', async () => {
  // The last one of a chunk, so that those after it stay where they are.
  const empty = (file, packets, sizeAt) => {
    const i = packets.findIndex(({ pos, size }, i) => i > packets.length / 3 && pos + size !== packets[i + 1].pos);
    file.writeUInt32BE(0, sizeAt(i));
  };
  await Promise.all([
    hurt('hurt-sound.mp4', 'a', (file, packets) => {
      const { pos, size } = packets[packets.length >> 1];
      file.fill(0xff, pos, pos + size); // for which the decoder has a word of its own, not "invalid data"
    }),
    hurt('empty-sound.mp4', 'a', empty),
    hurt('empty-picture.mp4', 'v', empty),
  ]);
  const good = await exported('mpeg4.mp4', 'unhurt.mp4', {}, {}, 'ffmpeg');
  const unhurt = await waveOf(good.path);
  for (const name of ['hurt-sound.mp4', 'empty-sound.mp4', 'empty-picture.mp4']) {
    const r = await exported(name, `from-${name}`, {}, {}, 'ffmpeg');
    assert.equal(r.video.nb_read_frames, '150', name);
    assert.ok(Math.abs(r.seconds - 6) < 0.06, `${name}: ${r.seconds} s`);
    for (const t of [1, 5.6]) {
      const off = difference(await still(r.path, t), await still(good.path, t), 3);
      assert.ok(off < 3, `${name}: at ${t} s the pictures differ by ${off}`);
    }
    const wave = await waveOf(r.path);
    for (const from of [0.5, 5.2]) {
      const [loudest, due] = [wave, unhurt].map((w) => w.subarray(from * 44100, (from + 0.5) * 44100).reduce((most, x) => Math.max(most, x), 0));
      assert.ok(due > 0.35 && Math.abs(loudest - due) < 0.03, `${name}: ${loudest} instead of ${due} from ${from} s on`);
    }
    const peaks = await page.run(async (name) => {
      const media = await load(name, 'ffmpeg');
      return media.peaks(6).then((all) => [...all], (error) => error.reason);
    }, name);
    assert.ok(Array.isArray(peaks) && peaks.length === 6 && peaks.every((p) => p > 0.35), `${name}: ${peaks}`);
  }
});

test('what is no damage is still told', async () => {
  const told = await page.run(async () => {
    const engine = faulty({ decode: 'ffmpeg', encode: 'ffmpeg' });
    const media = await engine.open(await bytes('mpeg4.mp4'));
    await media.export({ parts: [{ startUs: 0, endUs: 2e5 }] });
    engine.fail('exporter', { fault: 'unreadable' });
    const out = [await why(() => media.export({}))];
    engine.fail('screen', { fault: 'unreadable' });
    out.push(await why(() => media.peaks(6)), await why(() => media.export({ parts: [{ startUs: 0, endUs: 2e5 }] })));
    engine.close();
    // A file with sound alone, none of which can be decoded.
    const noise = new Uint8Array(await (await bytes('sound.m4a')).arrayBuffer());
    const view = new DataView(noise.buffer);
    for (let at = 0; at < noise.length; at += view.getUint32(at)) {
      if (String.fromCharCode(...noise.subarray(at + 4, at + 8)) === 'mdat') noise.fill(0, at + 8, at + view.getUint32(at));
    }
    const before = await storedFiles();
    const silent = await engines.browser.open(new Blob([noise]));
    out.push(await why(() => silent.export({})), (await storedFiles()) === before);
    return out;
  });
  assert.deepEqual(told, ['file-gone', 'file-gone', 'none', 'no-sound', true]);
});

test('where memory runs out is told as that, and nothing goes on without what it lacks', async () => {
  // FFmpeg is refused memory once, after it took some more bytes, and could have it again.
  const { good, bad, told, all } = await withFfmpeg('mpeg4.mp4', async (_, blob, config) => {
    const { grow } = WebAssembly.Memory.prototype;
    const uses = {
      open: (ff) => {
        const reader = ff.openReader(blob);
        const info = reader.info();
        reader.close();
        return JSON.stringify(info);
      },
      sound: (ff) => {
        const reader = ff.openReader(blob, { video: false });
        let samples = 0;
        for (let i = 0, some; i < 5 && (some = reader.readSound()) !== null; i++) samples += some.samples;
        reader.close();
        return samples;
      },
      job: (ff) => {
        const job = ff.openJob(blob, null, { ...config, parts: [{ startUs: 0, endUs: 8e4, speed: 1 }], audio: true });
        const got = [0, 0];
        for (let more = true; more; ) {
          more = job.step() !== 0;
          for (;;) {
            const [picture, sound] = [job.pull(), job.pullSound()];
            if (picture) got[0]++;
            if (sound) got[1] += sound[0].length;
            if (!picture && !sound) break;
          }
        }
        job.close();
        return got.join();
      },
    };
    const good = {};
    const bad = [];
    let [told, all] = [0, 0];
    for (const [name, use] of Object.entries(uses)) {
      good[name] = use(await loadFfmpeg());
      for (let left = 0; left < 3e6; left = Math.ceil(left * 1.09 + 500)) {
        const ff = await loadFfmpeg();
        const spare = ff.core._malloc(left + 1);
        let refused = 0;
        WebAssembly.Memory.prototype.grow = () => { throw new RangeError('No more.'); };
        for (let size = 1 << 24; size >= 64; size >>= 1) while (ff.core._malloc(size) !== 0);
        ff.core._free(spare);
        // Emscripten asks up to three times for one allocation.
        WebAssembly.Memory.prototype.grow = function (pages) {
          if (refused++ < 3) throw new RangeError('Not now.');
          return grow.call(this, pages);
        };
        let got;
        try {
          got = use(ff);
        } catch (error) {
          got = error.code ?? String(error);
        }
        WebAssembly.Memory.prototype.grow = grow;
        all++;
        if (got === -10009) told++;
        else if (got !== good[name]) bad.push([name, left, got]);
      }
    }
    return { good, bad, told, all };
  });
  assert.ok(JSON.parse(good.open).streams.length === 2 && good.sound > 0 && good.job.startsWith('2,'), JSON.stringify(good));
  assert.deepEqual(bad, []);
  assert.ok(told > all / 4, `${told} of ${all}`);
});

test('a picture that says it is larger than any costs itself alone, unless all are', async () => {
  // Pictures that are files of their own: some then say that they have 16000x16000 pixels, for which there is no memory.
  // Noise makes them long enough for FFmpeg to believe that.
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=1600x900:r=10:d=1,noise=alls=100:allf=t', '-c:v', 'mjpeg', '-q:v', '1', join(dir, 'motion.mov'));
  const whole = await readFile(join(dir, 'motion.mov'));
  for (const [name, hurt] of [['one', (i) => i === 5], ['rest', (i) => i > 2]]) {
    const file = Buffer.from(whole);
    let n = 0;
    for (let at = -1; (at = file.indexOf(Buffer.from([0xff, 0xc0, 0, 17, 8]), at + 1)) >= 0; n++) if (hurt(n)) file.writeUInt32BE(16000 * 65537, at + 5);
    assert.equal(n, 10);
    await writeFile(join(dir, `large-${name}.mov`), file);
  }
  const got = async (name, startUs) => withFfmpeg(name, (ff, blob, config, code) => {
    const { grow } = WebAssembly.Memory.prototype;
    WebAssembly.Memory.prototype.grow = function (pages) {
      if (pages > 1600) throw new RangeError('No more.');
      return grow.call(this, pages);
    };
    const job = ff.openJob(blob, null, { ...config, parts: [{ startUs: START, endUs: 1e6, speed: 1 }] });
    let pictures = 0;
    const end = code(() => { while (job.step() !== 0) while (job.pull()) pictures++; while (job.pull()) pictures++; });
    return [end, pictures];
  }, { START: startUs });
  assert.deepEqual(await got('motion.mov', 0), [0, 10]);
  assert.deepEqual(await got('large-one.mov', 0), [0, 9]);
  assert.deepEqual(await got('large-rest.mov', 0.4 * S), [-10009, 0]);
});

test('sound is read right with more than 2 GiB in use', async () => {
  const [few, many] = await withFfmpeg('mpeg4.mp4', async (_, blob) => {
    const out = [];
    for (const blocks of [0, 3]) {
      const ff = await loadFfmpeg();
      for (let i = 0; i < blocks; i++) if (ff.core._malloc(750 << 20) === 0) throw new Error('no memory for the test');
      const { pcm } = ff.openReader(blob, { video: false }).readSound();
      out.push([pcm.length, pcm.reduce((sum, x, i) => (sum * 31 + x + i) | 0, 0)]);
    }
    return out;
  });
  assert.ok(few[0] > 0);
  assert.deepEqual(many, few);
});

test('every part of an edit has the sound of its place, from its first moment on', async () => {
  // Before the sound lies what its encoder needs to begin, with `-opus_delay 2.5` a whole packet of it. That is no sound of
  // the film, but only there: a decoder leaves out as much of whatever it gets first. The tone rises, so each place has its own.
  // Opus needs 80 ms behind a seek until it sounds as it should, so a part that begins inside of it is compared behind that only.
  const edits = [[[0, 0.2], [0.5, 1], [0.1, 0.6]], [[0.5, 1], [0, 0.45]]];
  const sum = (a, b) => a.reduce((all, x, i) => all + x * b[i], 0);
  // Compare against the exact chirp formula fed to `aevalsrc` rather than host `ffmpeg` decoding the MKV:
  // FFmpeg 7.x writes AAC `CodecDelay` into Matroska without stripping it on decode, whereas FFmpeg 8.1+ (the Wasm engine) strips it.
  // Use `d=1.2` so edits ending at `1.0 s` stay clear of Opus tail `DiscardPadding` differences between FFmpeg 6/7 and 9.
  const chirp = (fromS, count) => Float32Array.from({ length: count }, (_, i) => {
    const t = fromS + i / 48000;
    return 0.4 * Math.sin(2 * Math.PI * (200 * t + 2000 * t * t));
  });
  for (const [codec, ...more] of [['aac'], ['opus'], ['opus', '-opus_delay', '2.5']]) for (const late of [0, 0.31]) {
    const name = `${codec}${more.length}-${late}.mkv`;
    await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=64x64:r=25:d=1.2', '-itsoffset', `${late}`, '-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*(200*t+2000*t*t)):s=48000:d=1.2',
      '-c:v', 'mpeg4', '-c:a', codec, ...more, '-strict', '-2', join(dir, name));
    const waves = await withFfmpeg(name, `(ff, blob, config) => ${JSON.stringify(edits)}.map((edit) => {
      const parts = edit.map(([from, to]) => ({ startUs: from * 1e6, endUs: to * 1e6, speed: 1 }));
      const job = ff.openJob(blob, null, { ...config, parts, audio: true, audioFilters: 'aresample=async=1:first_pts=0' });
      const all = [];
      for (let sound; (sound = job.pullSound()) !== false;) {
        while (job.pull());
        if (sound === null) job.step();
        else all.push(...sound[0]);
      }
      job.close();
      return all;
    })`);
    for (const [i, edit] of edits.entries()) {
      const wave = Float32Array.from(waves[i]);
      let begin = 0;
      for (const [from, to] of edit) {
        const part = `${name}, ${from} to ${to} s in edit ${i}`;
        const first = Math.max(from, late);
        const at = Math.round((begin + first - from) * 48000);
        // The times of Matroska are whole milliseconds, so the part before may end a little later, and the sound begin sooner.
        const before = wave.slice(Math.round(begin * 48000) + 72, Math.max(0, Math.min(at, Math.round((begin + to - from) * 48000)) - 48));
        assert.ok(before.every((x) => x === 0), `${part}: something is heard before the sound`);
        begin += to - from;
        for (const later of first >= to ? [] : codec === 'opus' && from > late ? [0.1] : [0, 0.1]) {
          const its = chirp(first - late + later, 480);
          let [best, off] = [-1, 0];
          for (let k = -72; k <= 72; k++) {
            const heard = wave.subarray(at + later * 48000 + k, at + later * 48000 + k + its.length);
            const alike = heard.length < its.length ? -1 : sum(its, heard) / Math.sqrt(sum(its, its) * sum(heard, heard) || 1);
            if (alike > best) [best, off] = [alike, k];
          }
          assert.ok(best > 0.9, `${part}: ${later} s behind its first sound it is only ${best} alike, ${off} samples off`);
        }
      }
    }
  }
});

test('a stretch of the sound comes with 16000 samples a second, each in its place', async () => {
  await ffmpeg('-i', join(dir, 'beeps.wav'), '-t', '10', '-c:a', 'aac', join(dir, 'beeps.m4a'));
  await ffmpeg('-i', join(dir, 'red.mp4'), '-itsoffset', '1', '-i', join(dir, 'tone.wav'), '-t', '3', '-c:v', 'copy', '-c:a', 'aac', join(dir, 'late-sound.mp4'));
  await ffmpeg('-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*200*t)|0.2*sin(2*PI*200*t):s=44100:d=2', join(dir, 'two.wav'));
  const r = await page.run(async () => {
    /** Where the sound begins and ends, in seconds, by what is louder than a tenth. */
    const heard = (all) => {
      const out = [];
      let last = -Infinity;
      all.forEach((v, i) => {
        if (Math.abs(v) < 0.1) return;
        if (i - last > 800) out.push([i / 16_000, 0]);
        out.at(-1)[1] = (last = i) / 16_000;
      });
      return out;
    };
    const loudest = (all) => all.reduce((most, v) => Math.max(most, Math.abs(v)), 0);
    const of = async (name, options) => {
      const media = await load(name);
      const all = await media.samples(options);
      const out = { count: all.length, heard: heard(all), loudest: loudest(all) };
      await media.close();
      return out;
    };
    const beeps = await load('beeps.wav');
    const stop = new AbortController();
    const stopped = why(() => beeps.samples({ signal: stop.signal }));
    stop.abort();
    return {
      beeps: await of('beeps.wav', { startUs: 3.1e6, endUs: 4.6e6 }), aac: await of('beeps.m4a', { startUs: 3.1e6, endUs: 4.6e6 }), hole: await of('hole.mkv'),
      late: await of('late-sound.mp4', { endUs: 2.5e6 }), short: await of('short-sound.mp4'), after: await of('short-sound.mp4', { startUs: 3e6, endUs: 4e6 }), two: await of('two.wav'),
      why: [
        await stopped, await why(() => beeps.samples({ startUs: 5e6, endUs: 5e6 })), await why(() => beeps.samples({ startUs: -1 })), await why(() => beeps.samples({ startUs: NaN })),
        await why(async () => (await load('silent.mp4')).samples()), await why(() => beeps.samples({ startUs: 19e6, endUs: 99e6 })),
      ],
    };
  });
  const near = (found, wanted, off, what) => {
    assert.equal(found.length, wanted.length, `${what}: ${JSON.stringify(found)}`);
    wanted.flat().forEach((at, i) => assert.ok(Math.abs(found.flat()[i] - at) < off, `${what}: ${JSON.stringify(found)}`));
  };
  const three = [[0.15, 0.2], [0.65, 0.7], [1.15, 1.2]];
  near(r.beeps.heard, three, 0.001, 'beeps');
  near(r.aac.heard, three, 0.003, 'aac');
  near(r.hole.heard, [[0, 1], [5, 6]], 0.03, 'hole');
  near(r.late.heard, [[1, 2.5]], 0.03, 'late');
  assert.deepEqual([r.beeps.count, r.short.count >= 95_900, r.after.count, r.after.loudest], [24_000, true, 16_000, 0]);
  assert.ok(Math.abs(r.two.loudest - 0.3) < 0.01, `both channels: ${r.two.loudest}`);
  assert.deepEqual(r.why, ['cancelled', 'bad-edit', 'bad-edit', 'bad-edit', 'no-sound', 'none']);
});

test('the sound of a file that breaks off is what is there of it', async () => {
  const part = await cutTo('lossless.mkv', 0.6);
  const r = await page.run(async (name) => {
    const media = await load(name);
    const out = { begin: await media.samples({ endUs: 2e6 }).then((all) => all.length, (error) => error.reason), all: await why(() => media.samples()), again: (await media.samples({ endUs: 1e6 })).length };
    await media.close();
    return out;
  }, part);
  assert.deepEqual(r, { begin: 32_000, all: 'incomplete', again: 16_000 });
});

test('a file without sound has no peaks, and one of an unknown codec no decoder', async () => {
  const file = await readFile(join(dir, 'mpeg4.mp4'));
  const at = file.indexOf('mp4v');
  file.write('zzzz', at);
  file.fill(0, at + 28, at + 32); // width and height
  file.write('free', file.indexOf('esds', at));
  await writeFile(join(dir, 'unknown.mp4'), file);
  const r = await page.run(async () => {
    const [mute, unknown] = [await load('silent.mp4'), await load('unknown.mp4')];
    return [
      await why(() => mute.peaks(4)), unknown.video.decodable, await why(() => unknown.export({})), await why(() => unknown.frame(0)), await why(() => unknown.plan({})),
      await why(() => unknown.play({}).done), (await unknown.peaks(4)).length,
    ];
  });
  assert.deepEqual(r, ['no-sound', false, 'no-decoder', 'no-decoder', 'no-decoder', 'no-decoder', 4]);
});

test('the page says how many bits a second the picture may have', async () => {
  const edit = { parts: [{ startUs: 0, endUs: 5 * S }] };
  const rate = (r) => Number(r.video.bit_rate);
  const plans = await page.run(async (edit) => {
    const out = {};
    for (const by of ['browser', 'ffmpeg']) {
      const media = await load('mpeg4.mp4', by);
      const [free, low] = [await media.plan(edit), await media.plan(edit, { videoBitRate: 300_000 })];
      out[by] = [free.bytes, low.bytes, 'bitRate' in low];
    }
    return out;
  }, edit);
  // With 160 kbit/s of sound, 5 s: as much as was asked for, twice that as MPEG-4.
  assert.deepEqual(plans, { browser: [Math.round((640 * 360 * 25 * 0.1 + 160_000) * 5 / 8), 287_500, false], ffmpeg: [Math.round((640 * 360 * 25 * 0.2 + 160_000) * 5 / 8), 475_000, false] });
  const [high, low] = [await exported('mpeg4.mp4', 'rate-high.mp4', edit, { videoBitRate: 2_000_000 }), await exported('mpeg4.mp4', 'rate-low.mp4', edit, { videoBitRate: 300_000 })];
  assert.deepEqual([high.encodedBy, low.encodedBy], ['browser', 'browser']);
  assert.ok(rate(low) < 450_000 && rate(high) > 2 * rate(low), `${rate(low)}, ${rate(high)}`);
  // The same by FFmpeg, from the start and when it takes over.
  const inside = await exported('mpeg4.mp4', 'rate-ffmpeg.mp4', edit, { videoBitRate: 500_000 }, 'ffmpeg');
  const after = await exported('mpeg4.mp4', 'rate-fallback.mp4', edit, { videoBitRate: 500_000 }, { fault: 'encoder', after: 20, always: true });
  assert.deepEqual([inside.encodedBy, after.encodedBy], ['ffmpeg', 'ffmpeg']);
  for (const r of [inside, after]) assert.ok(rate(r) > 750_000 && rate(r) < 1_300_000, `${rate(r)}`);
  const said = await page.run(async () => {
    const [mp4, live, sound] = [await load('mpeg4.mp4'), await load('live.mkv'), await load('tone.wav')];
    const bad = [];
    for (const videoBitRate of [0, -1, NaN, Infinity, '1000000', null]) bad.push(await why(() => mp4.export({}, { videoBitRate })), await why(() => mp4.plan({}, { videoBitRate })));
    return { video: mp4.video.bitRate, whole: mp4.bitRate, size: mp4.blob.size, live: [live.video.bitRate, live.bitRate, live.blob.size, live.durationUs], sound: sound.bitRate, bad };
  });
  assert.ok(said.video > 0 && said.video < said.whole && Math.abs(said.whole / ((said.size * 8) / 6) - 1) < 0.02, JSON.stringify(said));
  assert.ok(said.live[0] === 0 && Math.abs(said.live[1] / ((said.live[2] * 8e6) / said.live[3]) - 1) < 0.02, `${said.live}`);
  assert.ok(Math.abs(said.sound - 768_000) < 8000, `${said.sound}`);
  assert.deepEqual(said.bad, Array(12).fill('bad-edit'));
});

// Two halves, so that a wrong matrix shows and the edges do not count. Named SMPTE 170M, as all of ours that are this small.
let halves;
const halvesFile = () => (halves ??= (async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'color=red:s=640x360:r=25:d=1', '-vf', 'drawbox=w=320:c=0x00c000:t=fill', '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'halves-mpeg4.mp4'));
  return exported('halves-mpeg4.mp4', 'halves.mp4', {});
})());

test('the colours go by what the file names, not by what the browser says', async () => {
  await halvesFile();
  const [plain, wrong] = [await exported('halves.mp4', 'named.mp4', {}), await exported('halves.mp4', 'misnamed.mp4', {}, {}, { fault: 'misnamed' })];
  assert.deepEqual([wrong.decodedBy, wrong.fellBack, wrong.video.color_space], ['browser', null, 'smpte170m']);
  const off = difference(await still(wrong.path, 0.5), await still(plain.path, 0.5), 3);
  assert.ok(off < 2, `the pictures differ by ${off}`);
});

test('strong colours are those of an export, also where only the container names them or nothing does', async () => {
  await halvesFile();
  await ffmpeg('-i', join(dir, 'halves-mpeg4.mp4'), '-vf', 'scale=1280:720', '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'tall-halves-mpeg4.mp4'));
  await exported('tall-halves-mpeg4.mp4', 'tall-halves.mp4', {});
  const from = (file) => (name, matrix, ...args) => ffmpeg('-i', join(dir, file), '-c', 'copy', '-bsf:v', `h264_metadata=colour_primaries=2:transfer_characteristics=2:matrix_coefficients=${matrix}`, ...args, join(dir, name));
  const again = from('halves.mp4');
  const unknown = ['-color_primaries', 'unknown', '-color_trc', 'unknown'];
  const sd = ['-color_primaries', 'smpte170m', '-color_trc', 'smpte170m', '-colorspace', 'smpte170m'];
  await Promise.all([
    again('halves-container.mp4', 2, ...sd),
    again('halves-unnamed.mp4', 2, ...unknown, '-colorspace', 'unknown'),
    again('halves-matrix.mp4', 6, ...unknown, '-colorspace', 'smpte170m'),
    from('tall-halves.mp4')('tall-container.mp4', 2, ...sd),
  ]);
  for (const name of ['halves.mp4', 'halves-container.mp4', 'halves-unnamed.mp4', 'halves-matrix.mp4', 'tall-container.mp4']) {
    const found = await runWithCard(async (name) => {
      const out = [];
      for (const prefer of [{ draw: 'card' }, { draw: 'ffmpeg' }, { decode: 'ffmpeg' }]) {
        const engine = faulty(prefer);
        const media = await engine.open(await bytes(name));
        const c = new OffscreenCanvas(640, 360).getContext('2d');
        c.drawImage(await media.frame(0.5e6, {}), 0, 0, 640, 360);
        const { drawn } = await engine.counts('screen');
        engine.close();
        out.push({ drawn, colours: [100, 540].map((x) => [...c.getImageData(x, 180, 1, 1).data].slice(0, 3)) });
      }
      return out;
    }, name);
    const [card, ...others] = found;
    assert.deepEqual(others.map((one) => one.drawn), [0, 0], name);
    // Chrome on a Mac goes by the height where only the container names a matrix, and FFmpeg makes the picture then.
    assert.ok(card.drawn > 0 || (name === 'tall-container.mp4' && process.platform === 'darwin'), name);
    for (const { colours } of others) {
      const off = Math.max(...card.colours.flat().map((value, i) => Math.abs(value - colours.flat()[i])));
      assert.ok(off <= 4, `${name}: ${JSON.stringify(found)}`);
    }
  }
  // Where the browser goes by another matrix all the same, as Safari does, FFmpeg makes the pictures.
  const [frames, played, drawn, off] = await runWithCard(async () => {
    const engine = faulty({ draw: 'card' });
    const media = await engine.open(await bytes('halves.mp4'));
    for (const who of ['screen', 'player']) engine.fail(who, { fault: 'misnamed' });
    const c = new OffscreenCanvas(640, 360).getContext('2d', { willReadFrequently: true });
    const [frames, played] = [[], []];
    const look = (picture, all) => {
      c.drawImage(picture, 0, 0);
      picture.close();
      all.push([100, 540].flatMap((x) => [...c.getImageData(x * (c.canvas.width / 640), 180, 1, 1).data].slice(0, 3)));
    };
    for (const us of [0, 0.5e6]) look(await media.frame(us, {}), frames);
    const how = await media.play({}, { onPicture: (picture) => look(picture, played) }).done;
    const counts = await Promise.all(['screen', 'player'].map((who) => engine.counts(who)));
    engine.close();
    const off = Math.max(...[...frames, ...played].flatMap((all) => all.map((value, i) => Math.abs(value - [0, 193, 0, 253, 0, 0][i]))));
    return [frames.length, how === 'ended' && played.length > 0, counts.map((c) => c.drawn), off];
  });
  assert.deepEqual([frames, played, drawn], [2, true, [0, 0]]);
  assert.ok(off <= 6, `${off}`);
});

test('a file that names no matrix, or one that FFmpeg cannot turn into another, is shown and exported all the same', async () => {
  await browserFile();
  const again = (from, to, ...args) => ffmpeg('-i', join(dir, from), '-c', 'copy', ...args, join(dir, to));
  await Promise.all([
    again('hlg-av1.mp4', 'silent-av1.mp4', '-bsf:v', 'av1_metadata=color_primaries=2:transfer_characteristics=2:matrix_coefficients=2',
      '-color_primaries', 'unknown', '-color_trc', 'unknown', '-colorspace', 'unknown'), // which FFmpeg cannot decode
    again('h264.mp4', 'ycgco.mp4', '-an', '-colorspace', 'ycgco', '-bsf:v', 'h264_metadata=matrix_coefficients=8'),
    again('h264.mp4', 'constant.mp4', '-an', '-colorspace', 'bt2020c', '-bsf:v', 'h264_metadata=matrix_coefficients=10'),
    again('h264.mp4', 'unheard.mp4', '-an', '-colorspace', 'unknown', '-bsf:v', 'h264_metadata=matrix_coefficients=200'),
    again('mpeg4.mp4', 'ycgco.mkv', '-an', '-colorspace', 'ycgco'),
  ]);
  for (const [name, by] of [['silent-av1.mp4', 'browser'], ['ycgco.mp4', 'browser'], ['constant.mp4', 'browser'], ['unheard.mp4', 'browser'], ['ycgco.mkv', 'ffmpeg']]) {
    const edit = { parts: [{ startUs: 0, endUs: 0.12 * S }] };
    const r = await exported(name, `exported-${name}.mp4`, edit);
    assert.deepEqual([r.decodedBy, r.fellBack, r.video.nb_read_frames > 0], [by, null, true], name);
    const shown = await page.run(async (name, edit) => {
      const media = await load(name);
      const bitmap = await media.frame(0, { edit });
      let played = 0;
      const how = await media.play(edit, { onPicture: (picture) => (picture.close(), played++) }).done;
      return [bitmap.width > 0, how, played > 0];
    }, name, edit);
    assert.deepEqual(shown, [true, 'ended', true], name);
  }
});

test('a picture in full range keeps its colours, grey stays grey', async () => {
  const found = await withFfmpeg('mpeg4.mp4', (ff, blob, config) => {
    const out = [];
    for (const format of ['nv12', 'yuv420p', 'yuv420p10le']) for (const width of [512, 256]) {
      const job = ff.openJob(blob, null, { ...config, decodeOutside: true, videoFilters: '', width, height: 16, parts: [{ startUs: 0, endUs: 1e6, speed: 1, videoFilters: `scale=${width}:16:out_range=tv,format=yuv420p` }] });
      const deep = format === 'yuv420p10le';
      const set = ({ offset }, at, value) => (deep ? (ff.heap[offset + at * 2] = (value * 4) & 255, ff.heap[offset + at * 2 + 1] = (value * 4) >> 8) : (ff.heap[offset + at] = value));
      const planes = job.frame(format, 512, 16);
      const across = (plane) => plane.stride / (deep ? 2 : 1);
      // Bands of 8 pixels, so that making it smaller changes no value in their middle.
      for (let y = 0; y < 16; y++) for (let x = 0; x < 512; x++) set(planes[0], y * across(planes[0]) + x, 100 + (x >> 4));
      for (let y = 0; y < 8; y++) for (let x = 0; x < 256; x++) for (const c of [0, 1]) {
        if (format === 'nv12') set(planes[1], y * across(planes[1]) + x * 2 + c, 112 + (x >> 3));
        else set(planes[1 + c], y * across(planes[1 + c]) + x, 112 + (x >> 3));
      }
      job.push(0, 1e6, 1, true, 2, 2);
      job.pushEnd();
      const f = job.pull();
      const middles = (plane, n) => Array.from({ length: 32 }, (_, i) => ff.heap[plane.offset + 4 * plane.stride + Math.floor(((i + 0.5) * n) / 32)]);
      out.push([format, width, middles(f.planes[0], width), middles(f.planes[1], width / 2), middles(f.planes[2], width / 2)]);
      job.close();
    }
    return out;
  });
  for (const [format, width, y, u, v] of found) {
    // Ten bits are dithered when they become eight.
    const [step, most] = format === 'yuv420p10le' ? [4 / 1023, 1] : [1 / 255, 0.6];
    y.forEach((value, i) => assert.ok(Math.abs(value - (100 + i) * 219 * step - 16) < most, `${format} ${width}: light ${100 + i} became ${value}`));
    for (const c of [u, v]) c.forEach((value, i) => assert.ok(Math.abs(value - (i - 16) * 224 * step - 128) < most, `${format} ${width}: colour ${112 + i} became ${value}`));
  }
});

test('plain video that the browser gives as RGB looks as it does otherwise', async () => {
  await browserFile();
  await tallFile();
  await exported('pale.mp4', 'pale-h264.mp4', {}); // whose colours stay in RGB by the other matrix too
  // In the stream and in the container.
  const renamed = (from, to, matrix, name) => ffmpeg('-i', join(dir, `${from}.mp4`), '-c', 'copy', '-colorspace', name, '-bsf:v', `h264_metadata=matrix_coefficients=${matrix}`, join(dir, `${to}.mp4`));
  await Promise.all([renamed('tall', 'tall-sd', 6, 'smpte170m'), renamed('pale-h264', 'small-hd', 1, 'bt709'), renamed('h264', 'small-unnamed', 2, 'unknown')]);
  const edit = { parts: [{ startUs: 0, endUs: 1 * S }], brightness: 0.1 };
  // Firefox takes all for BT.709 whose stream names nothing, so FFmpeg decodes what is in another matrix.
  const guessed = ['ffmpeg', 'decode: RGB of colours it may have guessed'];
  for (const [name, by, why] of [['tall', 'browser', null], ['small-hd', 'browser', null], ['h264', ...guessed], ['small-unnamed', ...guessed], ['tall-sd', ...guessed]]) {
    const [plain, rgb] = [await exported(`${name}.mp4`, `${name}-yuv.mp4`, edit), await exported(`${name}.mp4`, `${name}-rgb.mp4`, edit, {}, { fault: 'rgb' })];
    assert.deepEqual([rgb.decodedBy, rgb.fellBack, rgb.video.nb_read_frames, rgb.video.color_space], [by, why, '25', plain.video.color_space]);
    for (const t of [0, 0.5, 0.9]) {
      const off = difference(await still(rgb.path, t), await still(plain.path, t), 3);
      assert.ok(off < 3, `${name} at ${t} s: the pictures differ by ${off}`);
    }
  }
  // Each channel by itself, in both orders of the bytes, both matrices, both ranges and with too little blue, and sizes that are odd.
  const found = await withFfmpeg('mpeg4.mp4', (ff, blob, config) => {
    const out = [];
    for (const [width, height] of [[64, 64], [63, 61], [1, 1], [1280, 720]]) for (const format of ['rgb0', 'bgr0', 'rgba', 'bgra']) for (const named of [0, 1, 6]) for (const how of ['full', 'squashed', 'short of blue']) for (const rgb of [[255, 0, 0], [0, 255, 0], [0, 0, 255], [255, 255, 255], [0, 0, 0], [200, 90, 30]]) {
      const job = ff.openJob(blob, null, { ...config, decodeOutside: true, videoFilters: '', width: 64, height: 64, parts: [{ startUs: 0, endUs: 1e6, speed: 1, videoFilters: 'scale=64:64:flags=area' }] });
      const [{ offset, stride }] = job.frame(format, width, height);
      const [r, g, b] = rgb;
      // As libyuv makes it: U times 2, and not times 2.112 as in BT.709 or 2.018 as in BT.601.
      const [kr, kb] = named === 1 || (named === 0 && height >= 720) ? [0.2126, 0.0722] : [0.299, 0.114];
      const light = kr * r + (1 - kr - kb) * g + kb * b;
      const less = how === 'short of blue' ? Math.round(light + ((b - light) * 224) / 255 / (1 - kb)) : b;
      const four = format.startsWith('b') ? [less, g, r] : [r, g, less];
      for (let y = 0; y < height; y++) for (let x = 0; x < width; x++) ff.heap.set([...four, 0], offset + y * stride + x * 4);
      job.push(0, 1e6, named, how !== 'squashed', 2, 2, how === 'short of blue');
      job.pushEnd();
      const f = job.pull();
      out.push({ width, height, format, named, how, rgb, matrix: f.matrix, yuv: f.planes.map((p) => ff.heap[p.offset]), last: ff.heap[f.planes[0].offset + 63 * f.planes[0].stride + 63] });
      job.close();
    }
    return out;
  });
  assert.equal(found.length, 864);
  for (const { width, height, format, named, how, rgb: [r, g, b], matrix, yuv, last } of found) {
    assert.equal(matrix === 1, named === 0 ? height === 720 : named === 1, `matrix ${matrix} of ${width}x${height}`);
    const [kr, kb] = matrix === 1 ? [0.2126, 0.0722] : [0.299, 0.114];
    const y = kr * r + (1 - kr - kb) * g + kb * b;
    // What is not full was made of studio range as if that were full, so it has the levels of the film already.
    const [black, light, colour] = how === 'squashed' ? [0, 1, 1] : [16, 219 / 255, 224 / 255];
    const due = [black + y * light, 128 + ((b - y) / (1 - kb) / 2) * colour, 128 + ((r - y) / (1 - kr) / 2) * colour];
    const off = Math.max(...due.map((x, i) => Math.abs(x - yuv[i])), Math.abs(last - due[0]));
    assert.ok(off <= 2, `${width}x${height} ${format} ${how} ${[r, g, b]}: ${yuv} instead of ${due}`);
  }
});

/** Runs `f` where there are WebGL and WebGPU, which the processor stands in for: the engine draws there when it is told to. */
const runWithCard = async (f, ...values) => {
  withCard ??= launch({ args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist', '--enable-unsafe-webgpu', '--use-webgpu-adapter=swiftshader'] }).then(async (chrome) => ({ chrome, page: await enginePage(chrome) }));
  return (await withCard).page.run(f, ...values);
};

/** From 0.5 s to 2.5 s of a video, there after 0.6 s. */
const NEARER = { fromUs: 0.5 * S, untilUs: 2.5 * S, x: 0.45, y: 0.1, width: 0.35 };

test('what the graphics card draws looks as FFmpeg makes it, and is never copied', async () => {
  await browserFile();
  const two = { parts: [{ startUs: 0, endUs: 2e6 }, { startUs: 4e6, endUs: 5e6, look: 'warm', zoom: 1.5 }] };
  const cases = [
    ...['film', 'warm', 'cool', 'fade', 'mono'].map((look) => [{ look }]),
    [{}], [{ brightness: 0.4, contrast: 1.4 }], [{ saturation: 0.3, warmth: -0.8 }], [{ rotate: 1, flip: true }], [{ rotate: 3 }],
    [{ aspect: 9 / 16, zoom: 1.5, center: { x: 0.2, y: 0.9 } }], [{ tilt: 12, aspect: 1 }], [two, 1e6], [two, 2.5e6],
    [{ fadeInUs: 2e6 }, 0.52e6], [{ fadeOutUs: 1e6 }, 5.6e6],
    // Fades that begin and end between two frames, and one shorter than a frame.
    [{ fadeOutUs: 1e5 }, 5.9e6], [{ fadeOutUs: 1e5 }, 5.94e6], [{ fadeInUs: 1e4 }, 0], [{ fadeInUs: 1e4 }, 0.04e6],
    // What the colours make brighter than white is not cut off before it fades.
    [{ brightness: 0.3, fadeInUs: 2e6 }], [{ saturation: 1.5, fadeInUs: 2e6 }], [{ look: 'warm', fadeInUs: 2e6 }],
    // On the way to a piece of the frame, there, and with all that changes what the frame shows.
    ...[{}, { rotate: 1, flip: true }, { aspect: 9 / 16, zoom: 1.5, center: { x: 0.2, y: 0.9 } }, { tilt: 12, aspect: 1 }, { look: 'warm', fadeInUs: 2e6 }]
      .flatMap((more) => [[{ ...more, zooms: [NEARER] }, 0.9e6], [{ ...more, zooms: [NEARER] }, 1.5e6]]),
  ].map(([edit, us = 1.5e6]) => ({ edit, us }));
  const r = await runWithCard(async (cases) => {
    const out = [];
    const of = (draw) => faulty({ draw });
    const engines = [of('card'), of('ffmpeg')];
    const media = [];
    for (const engine of engines) media.push(await engine.open(await bytes('h264.mp4')));
    for (const { edit, us } of cases) for (const box of [{}, { maxWidth: 320, maxHeight: 320 }]) {
      const [a, b] = await Promise.all(media.map((m) => m.frame(us, { edit, ...box })));
      const size = [a.width, a.height, b.width, b.height];
      const [x, y] = await Promise.all([a, b].map(async (bitmap) => new Uint8Array(await pixels(bitmap).arrayBuffer())));
      let sum = 0;
      for (let i = 0; i < x.length; i++) sum += Math.abs(x[i] - y[i]);
      out.push({ size, off: (sum / x.length) * (4 / 3) });
    }
    const counts = await Promise.all(engines.map((engine) => engine.counts('screen')));
    engines.forEach((engine) => engine.close());
    return { out, counts };
  }, cases);
  r.out.forEach(({ size, off }, i) => {
    const what = `${JSON.stringify(cases[i >> 1])}${i % 2 ? ', small' : ''}`;
    assert.deepEqual(size.slice(0, 2), size.slice(2), what);
    // Of a smaller picture FFmpeg has the colours, unlike the light, at half its size.
    assert.ok(off < (i % 2 ? 3.5 : 1), `${what}: the pictures differ by ${off}`);
  });
  const [card, ff] = r.counts;
  assert.deepEqual([card.copied, card.drawn, ff.drawn], [0, 2 * cases.length, 0]);
  assert.ok(ff.copied > 0);
});

// There the worker reads back what the graphics card has drawn.
const MAC_FIREFOX = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10.15; rv:162.0) Gecko/20100101 Firefox/162.0';

/** What plays, picture by picture, drawn as `draw` says; `fault`: what goes wrong on the way; `as`: what the browser calls itself. */
const drawn = (name, edit, draw, fault = null, as = null) => runWithCard(async (name, edit, draw, fault, as) => {
  const engine = faulty({ draw });
  if (as !== null) engine.fail('player', { fault: 'named', as });
  const media = await engine.open(await bytes(name));
  if (fault !== null) engine.fail('player', fault);
  const [at, lights] = [[], []];
  const c = new OffscreenCanvas(16, 9).getContext('2d', { willReadFrequently: true });
  c.imageSmoothingQuality = 'high'; // all of the picture counts
  const playback = media.play(edit, {
    maxWidth: 320, maxHeight: 320,
    onPicture(picture, us) {
      c.drawImage(picture, 0, 0, 16, 9);
      picture.close();
      at.push(us);
      lights.push(Math.round(c.getImageData(0, 0, 16, 9).data.reduce((sum, v) => sum + v, 0) / (16 * 9 * 4) * (4 / 3) - 85));
    },
  });
  const how = await playback.done;
  const { decoded, copied, drawn, readBack } = await engine.counts('player');
  engine.close();
  return { how, at, lights, decoded, copied, drawn, readBack };
}, name, edit, draw, fault, as);

test('what plays is drawn on the graphics card, as light as FFmpeg makes it', async () => {
  await browserFile();
  const edit = { parts: [{ startUs: 0, endUs: S }, { startUs: 3 * S, endUs: 4 * S, speed: 2, fadeInUs: 0.2 * S }], fadeInUs: 0.4 * S, look: 'fade' };
  const [card, ff] = [await drawn('h264.mp4', edit, 'card'), await drawn('h264.mp4', edit, 'ffmpeg')];
  assert.deepEqual([card.how, card.copied, ff.drawn], ['ended', 0, 0]);
  assert.ok(card.drawn >= card.at.length && card.at.length > 3, `${card.at.length} of ${card.drawn}`);
  assert.ok(card.at.every((us, i) => us % 40000 === 0 && (i === 0 || us > card.at[i - 1])), `${card.at}`);
  let both = 0;
  ff.at.forEach((us, i) => {
    const same = card.at.indexOf(us);
    if (same < 0) return; // left out on a busy machine
    both++;
    assert.ok(Math.abs(card.lights[same] - ff.lights[i]) <= 12, `at ${us}: ${card.lights[same]} and ${ff.lights[i]}`);
  });
  assert.ok(both > 3, `${both}`);
});

test('a page can hand what the graphics card draws to WebGPU, and none of it is clear', async () => {
  await browserFile();
  const r = await runWithCard(async () => {
    const device = await (await navigator.gpu.requestAdapter()).requestDevice();
    const errors = [];
    device.onuncapturederror = ({ error }) => errors.push(error.message);
    /** By how much the picture differs there from what a 2D canvas shows of it. */
    const off = async (picture) => {
      const [width, height] = [picture.displayWidth ?? picture.width, picture.displayHeight ?? picture.height];
      const texture = device.createTexture({ size: [width, height], format: 'rgba8unorm', usage: GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT });
      device.queue.copyExternalImageToTexture({ source: picture }, { texture }, [width, height]);
      const c = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
      c.drawImage(picture, 0, 0);
      picture.close();
      const row = Math.ceil(width / 64) * 256;
      const buffer = device.createBuffer({ size: row * height, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
      const encoder = device.createCommandEncoder();
      encoder.copyTextureToBuffer({ texture }, { buffer, bytesPerRow: row }, [width, height]);
      device.queue.submit([encoder.finish()]);
      await buffer.mapAsync(GPUMapMode.READ);
      const there = new Uint8Array(buffer.getMappedRange());
      const { data } = c.getImageData(0, 0, width, height);
      let sum = 0;
      for (let i = 3; i < data.length; i += 4) if (data[i] !== 255) errors.push(`clear at ${i >> 2}`);
      for (let y = 0; y < height; y++) for (let x = 0; x < width * 4; x++) sum += Math.abs(there[y * row + x] - data[y * width * 4 + x]);
      return sum / data.length;
    };
    const engine = faulty({ draw: 'card' });
    const media = await engine.open(await bytes('h264.mp4'));
    const all = [off(await media.frame(1e6, { edit: { look: 'warm' }, maxWidth: 320, maxHeight: 320 }))];
    await media.play({ parts: [{ startUs: 0, endUs: 1e6 }] }, { maxWidth: 320, maxHeight: 320, onPicture: (picture) => all.push(off(picture)) }).done;
    const { drawn } = await engine.counts('player');
    engine.close();
    return { all: await Promise.all(all), drawn, errors };
  });
  assert.deepEqual(r.errors, []);
  assert.ok(r.drawn > 0 && r.all.length > 2 && r.all.every((off) => off < 1), `${r.drawn} ${r.all}`);
});

for (const [what, fault, as] of [
  ['a graphics card that goes away', 'gone', null],
  ['a graphics card that goes away where it is read back', 'gone', MAC_FIREFOX],
  ['a canvas that takes no more of what is read back', 'refuses', MAC_FIREFOX],
]) {
  const last = fault === 'gone' ? 0 : 1; // has the card drawn the picture with which it goes wrong?
  test(`${what} is replaced by FFmpeg, and nothing is black`, async () => {
    await browserFile();
    const r = await drawn('h264.mp4', { parts: [{ startUs: 0, endUs: 2 * S }] }, 'card', { fault, after: 12 }, as);
    assert.equal(r.how, 'ended');
    assert.ok(r.copied > 0 && r.drawn === 12 + last, `${r.copied} ${r.drawn}`);
    assert.equal(r.readBack, as === null ? 0 : r.drawn);
    // FFmpeg starts from the clock, so what is on screen just then may come once more.
    assert.ok(r.at.at(-1) > 1.5 * S && r.at.every((us, i) => i === 0 || us >= r.at[i - 1]), `${r.at}`);
    assert.ok(r.lights.every((light) => light > 10), `${r.lights}`);
    const still = await runWithCard(async (fault, as) => {
      const engine = faulty({ draw: 'card' });
      if (as !== null) engine.fail('screen', { fault: 'named', as });
      const media = await engine.open(await bytes('h264.mp4'));
      await media.frame(0);
      engine.fail('screen', { fault, after: 0 });
      const data = new Uint8Array(await pixels(await media.frame(1e6)).arrayBuffer());
      const again = await media.frame(2e6, { edit: { look: 'film' } });
      const { copied, drawn, readBack } = await engine.counts('screen');
      engine.close();
      return { light: data.reduce((sum, v, i) => (i % 4 === 3 ? sum : sum + v), 0) / (data.length * 0.75), width: again.width, copied, drawn, readBack };
    }, fault, as);
    assert.ok(still.light > 40, `${still.light}`);
    assert.deepEqual([still.width, still.copied, still.drawn, still.readBack], [640, 2, 1 + last, as === null ? 0 : 1 + last]);
  });
}

test('what is read back from the graphics card is the picture that others hand over, single and played', async () => {
  await browserFile();
  const lies = { startUs: 3 * S, endUs: 4 * S, atUs: 0, box: { x: 0.55, y: 0.45, width: 0.4, height: 0.5 } };
  const parts = [{ startUs: 0, endUs: 0.6 * S }, { startUs: 3 * S, endUs: 3.6 * S }];
  const blurred = { aspect: 1, parts: [{ startUs: 0, endUs: 2 * S, fit: 'blur' }] };
  const cases = Object.entries({
    'as it is': {},
    'turned and flipped': { rotate: 1, flip: true },
    'a piece, askew': { aspect: 9 / 16, zoom: 1.5, center: { x: 0.2, y: 0.9 }, tilt: 12 },
    'blurred beside itself': blurred,
    'on its way nearer': { ...blurred, zooms: [{ fromUs: 0, untilUs: 2 * S, x: 0.45, y: 0.1, width: 0.35, easeUs: 0.8 * S }] },
    'in other colours, from black': { look: 'warm', contrast: 1.2, fadeInUs: 0.8 * S },
    'covered': { covers: [{ startUs: 0, endUs: 2 * S, x: 0.1, y: 0.1, width: 0.3, height: 0.4, look: 'blur' }, { startUs: 0, endUs: 2 * S, x: 0.6, y: 0.5, width: 0.3, height: 0.4, look: 'blocks' }] },
    'one part becomes the other': { parts: [parts[0], { ...parts[1], enter: { kind: 'dissolve', lengthUs: 0.4 * S } }] },
    'one part pushes the other out': { parts: [parts[0], { ...parts[1], enter: { kind: 'push', from: 'bottom', lengthUs: 0.4 * S } }] },
    'one lies on the other': { over: [{ ...lies, radius: 0.2 }] },
    'one comes in over the other, all turned': { rotate: 1, over: [{ ...lies, radius: 0.2, enter: { kind: 'pop', durUs: 0.8 * S } }] },
  });
  const r = await runWithCard(async (cases, as) => {
    const engines = [faulty({ draw: 'card' }), faulty({ draw: 'card' })];
    for (const who of ['screen', 'player']) engines[1].fail(who, { fault: 'named', as });
    const medias = await Promise.all(engines.map(async (engine) => engine.open(await bytes('h264.mp4'))));
    const [box, S] = [{ maxWidth: 640, maxHeight: 640 }, 1e6];
    const numbers = async (picture) => new Uint8Array(await pixels(picture).arrayBuffer());
    /** How far two pictures are apart at most, in how many numbers by more than a step, and how much light there is in them. */
    const apart = async (...pictures) => {
      const [a, b] = await Promise.all(pictures);
      let [most, many, light] = [a.length === b.length ? 0 : Infinity, 0, 0];
      for (let i = 0; i < a.length; i++) {
        const off = Math.abs(a[i] - b[i]);
        most = Math.max(most, off);
        if (off > 1) many++;
        if (i % 4 < 3) light += a[i];
      }
      return { most, many: many / a.length, light: light / (a.length * 0.75) };
    };
    const [out, times] = [[], []];
    for (const [what, edit] of cases) {
      for (const us of [0.3 * S, 0.7 * S]) out.push([`${what}, at ${us}`, await apart(...medias.map((media) => media.frame(us, { edit, ...box }).then(numbers)))]);
      // Paused, it makes those of half a second and leaves none out, however busy the machine is.
      const played = await Promise.all(medias.map(async (media) => {
        const all = new Map();
        const playback = media.play(edit, { ...box, fromUs: 0.2 * S, onPicture: (picture, us) => all.set(us, numbers(picture)) });
        playback.pause();
        while (playback.picturesUntilUs < 0.7 * S && !playback.finished) await new Promise((resolve) => setTimeout(resolve, 10));
        for (const { picture, atUs } of playback.pictures.splice(0, 12)) all.set(atUs, numbers(picture));
        playback.stop();
        await playback.done;
        return all;
      }));
      times.push(played.map((all) => [...all.keys()].join()));
      for (const [us, picture] of played[0]) out.push([`${what}, played at ${us}`, await apart(picture, played[1].get(us) ?? [])]);
    }
    // What was on its way when it stops is closed too, also a picture made of two.
    const [, engine] = engines;
    engine.fail('player', { fault: 'slow-card', ms: 60 });
    const stopped = {};
    for (const what of ['as it is', 'one part becomes the other', 'one lies on the other']) {
      let first;
      const isThere = new Promise((resolve) => (first = resolve));
      const playback = medias[1].play(Object.fromEntries(cases)[what], { ...box, fromUs: 0.3 * S, onPicture: (picture) => (picture.close(), first()) });
      await isThere;
      playback.stop();
      const how = await playback.done;
      await new Promise((resolve) => setTimeout(resolve, 500));
      const { bitmaps, held } = await engine.counts('player');
      stopped[what] = { how, bitmaps, held };
    }
    const counts = await Promise.all(engines.flatMap((engine) => ['screen', 'player'].map((who) => engine.counts(who))));
    for (const engine of engines) engine.close();
    return { out, times, stopped, counts: counts.map(({ copied, drawn, readBack, bitmaps, held }) => ({ copied, isDrawn: drawn > 0, readBack, bitmaps, held })) };
  }, cases, MAC_FIREFOX);
  if (process.env.LOOK) for (const [what, { most, many, light }] of r.out) console.log(what, most, many, light.toFixed(1));
  // The card draws it from the other end, and rounds some numbers the other way there.
  for (const [what, { most, many, light }] of r.out) assert.ok(most <= 8 && many < 1e-4 && light > 5, `${what}: up to ${most} apart, ${many} of all by more than 1, light ${light}`);
  const half = Array.from({ length: 13 }, (_, i) => 0.2 * S + i * 40_000).join();
  for (const [i, times] of r.times.entries()) assert.deepEqual(times, [half, half], cases[i][0]);
  for (const [what, one] of Object.entries(r.stopped)) assert.deepEqual(one, { how: 'stopped', bitmaps: 0, held: 0 }, what);
  const [screen, player, readScreen, readPlayer] = r.counts;
  for (const usual of [screen, player]) assert.deepEqual(usual, { copied: 0, isDrawn: true, readBack: 0, bitmaps: 0, held: 0 });
  for (const { readBack, ...read } of [readScreen, readPlayer]) assert.deepEqual([read, readBack > 2 * cases.length], [{ copied: 0, isDrawn: true, bitmaps: 0, held: 0 }, true]);
});

test('the graphics card is left alone where it is slow, and with what it cannot show', async () => {
  await browserFile();
  const drawn = async (cases) => {
    const out = [];
    for (const [name, prefer] of cases) {
      const engine = faulty(prefer);
      const media = await engine.open(await bytes(name));
      const { width } = await media.frame(0);
      out.push([name, width > 0, (await engine.counts('screen')).drawn]);
      engine.close();
    }
    return out;
  };
  assert.deepEqual(await page.run(drawn, [['h264.mp4', {}]]), [['h264.mp4', true, 0]]);
  const found = await runWithCard(drawn, [['h264.mp4', {}], ['h264.mp4', { draw: 'ffmpeg' }], ['hlg.webm', { draw: 'card' }], ['mpeg4.mp4', { draw: 'card' }]]);
  // The first one: the processor stands in for a card, whatever the browser says of that.
  assert.deepEqual(found, [['h264.mp4', true, 0], ['h264.mp4', true, 0], ['hlg.webm', true, 0], ['mpeg4.mp4', true, 0]]);
});

test('HDR without a format is drawn by the graphics card, among other files too, and looks as FFmpeg makes it', async () => {
  await browserFile();
  const r = await runWithCard(async () => {
    const out = { stills: [], played: [], counts: [] };
    const looks = [{}, { look: 'mono' }, { look: 'film', brightness: 0.1 }];
    const covers = ['blur', 'blocks', 'plain'].map((look, i) => ({ startUs: 0, endUs: 1e6, x: 0.04 + 0.32 * i, y: 0.2, width: 0.28, height: 0.6, look, shape: i === 1 ? 'round' : 'box', colour: '#c08060' }));
    for (const [draw, isSurface] of [['card', true], ['ffmpeg', true], ['card', false]]) {
      const engine = faulty({ draw });
      if (isSurface) for (const who of ['screen', 'player']) engine.fail(who, { fault: 'surface' });
      const [plain, hdr] = [await engine.open(await bytes('h264.mp4')), await engine.open(await bytes('hlg.webm'))];
      const reel = engine.join({ 1: plain, 2: hdr });
      const own = { file: 2, startUs: 0, endUs: 4e5 };
      const parts = [{ file: 1, startUs: 0, endUs: 4e5 }, ...looks.map((look) => ({ ...own, ...look })), { file: 1, startUs: 4e5, endUs: 8e5 }];
      const zooms = [{ fromUs: 8e5, untilUs: 12e5, x: 0.4, y: 0.3, width: 0.5, easeUs: 1e5 }];
      const edit = { canvas: { width: 640, height: 360, fps: 25 }, parts, fadeOutUs: 2e5, zooms };
      const read = async (picture) => new Uint8Array(await pixels(picture).arrayBuffer());
      const stills = [];
      for (const us of [2e5, 6e5, 10e5, 14e5, 18e5]) stills.push(await read(await reel.frame(us, { edit })));
      for (const look of [...looks, { covers }]) stills.push(await read(await hdr.frame(2e5, { edit: look }))); // by itself
      let played = 0;
      const how = await reel.play(edit, { onPicture: (picture) => (picture.close(), played++) }).done;
      out.stills.push(stills);
      out.played.push([how, played]);
      out.counts.push([await engine.counts('screen'), await engine.counts('player')].map(({ drawn, copied }) => ({ drawn, copied })));
      engine.close();
    }
    const off = (a, b) => a.reduce((sum, v, i) => sum + Math.abs(v - b[i]), 0) / a.length * (4 / 3);
    return { ...out, stills: out.stills[0].map((still, i) => off(still, out.stills[1][i])), light: out.stills[0].map((still) => still.reduce((sum, v) => sum + v, 0) / still.length) };
  });
  const [card, ff, deep] = r.counts;
  assert.ok(card.every(({ drawn, copied }) => drawn > 0 && copied === 0), `${JSON.stringify(card)}`);
  assert.ok(ff.every(({ drawn }) => drawn === 0), `${JSON.stringify(ff)}`);
  // Of pictures with a format FFmpeg has all 10 bits, and so it makes them, and the others of the film with them.
  assert.ok(deep[1].copied > 0, `${JSON.stringify(deep)}`);
  // Below 720 lines FFmpeg has to change the matrix too where files are joined, and is up to 5 off by that itself.
  assert.ok(r.stills.slice(0, 5).every((off) => off < 4) && r.stills.slice(5).every((off) => off < 1), `${r.stills}`);
  assert.ok(r.light.every((light) => light > 70), `${r.light}`); // the alpha alone is 64
  assert.ok(r.played.every(([how, n]) => how === 'ended' && n > 5), `${r.played}`);
});

test('a graphics card slower than the video is never asked for more than a few pictures, and the sound goes on', async () => {
  await browserFile();
  const r = await runWithCard(async () => {
    const engine = faulty({ draw: 'card' });
    const media = await engine.open(await bytes('h264.mp4'));
    engine.fail('player', { fault: 'slow-card', ms: 200 });
    engine.fail('screen', { fault: 'slow-card', ms: 50 });
    const [at, states] = [[], []];
    const playback = media.play({ parts: [{ startUs: 0, endUs: 4e6 }] }, { onState: (state) => states.push(state), onPicture: (picture, us) => (picture.close(), at.push(us)) });
    const how = await playback.done;
    let thumbs = 0;
    await media.thumbnails(Array.from({ length: 12 }, (_, i) => i * 4e5), ({ bitmap }) => (bitmap.close(), thumbs++));
    const [player, screen] = [await engine.counts('player'), await engine.counts('screen')];
    engine.close();
    return { how, at, states, thumbs, drawn: player.drawn, asked: [player.asked, screen.asked] };
  });
  assert.deepEqual([r.how, r.states, r.thumbs], ['ended', ['playing', 'ended'], 12]);
  assert.ok(r.asked.every((most) => most >= 2 && most <= 3), `${r.asked}`);
  // 20 in 4 s are all that it can do, over the whole video; the others are left out.
  assert.ok(r.drawn >= 8 && r.drawn <= 26 && r.at.at(-1) > 3 * S, `${r.drawn}: ${r.at}`);
});

test('scrubbing forward on the graphics card reuses the decoder and matches FFmpeg on B pictures', async () => {
  const times = [0, 0.08, 0.16, 0.17, 0.24, 0.32, 0.4, 0.48, 0.56, 0.64, 0.72, 0.8, 0.24, 1.8, 1.96].map((s) => Math.round(s * S));
  const r = await runWithCard(async (times) => {
    const engines = [faulty({ draw: 'card' }), faulty({ draw: 'ffmpeg' })];
    const media = [];
    for (const engine of engines) media.push(await engine.open(await bytes('order.mp4')));
    const diffs = [];
    for (const us of times) {
      const [a, b] = await Promise.all(media.map((m) => m.frame(us, { edit: { look: 'film', brightness: 0.15 } })));
      const [x, y] = await Promise.all([a, b].map(async (bitmap) => new Uint8Array(await pixels(bitmap).arrayBuffer())));
      let sum = 0;
      for (let i = 0; i < x.length; i++) sum += Math.abs(x[i] - y[i]);
      diffs.push((sum / x.length) * (4 / 3));
    }
    const counts = await Promise.all(engines.map((engine) => engine.counts('screen')));
    engines.forEach((engine) => engine.close());
    return { diffs, counts };
  }, times);
  r.diffs.forEach((off, i) => assert.ok(off < 1.5, `at ${times[i]}: off=${off}`));
  const [card, ff] = r.counts;
  // Forward scrubs reuse the warm decoder instead of restarting from the keyframe at every step.
  assert.equal(card.copied, 0);
  assert.ok(card.decoded < ff.decoded, `expected card.decoded (${card.decoded}) < ff.decoded (${ff.decoded})`);
});

test('scrubbing to the end finishes when the decoder holds only a few open pictures', async () => {
  await browserFile();
  const r = await runWithCard(async () => {
    const engine = faulty({ draw: 'card' });
    const media = await engine.open(await bytes('h264.mp4'));
    engine.fail('screen', { fault: 'pool', most: 4 });
    const d = media.durationUs;
    const times = [0, 40000, d / 2, d - 400000, d - 200000, d - 100000, d - 1];
    let ok = 0;
    for (const us of times) {
      const pic = await Promise.race([
        media.frame(Math.round(us)),
        new Promise((_, reject) => setTimeout(() => reject(new Error(`timeout at ${us}`)), 6000)),
      ]);
      if (pic && pic.width > 0) ok++;
      pic?.close();
    }
    const { copied, drawn } = await engine.counts('screen');
    engine.close();
    return { ok, total: times.length, copied, drawn };
  });
  assert.deepEqual([r.ok, r.copied, r.drawn], [r.total, 0, r.total]);
});

test('colourTables matches FFmpeg lutyuv byte for byte', async () => {
  await browserFile();
  const r = await page.run(async () => {
    const blob = await bytes('h264.mp4');
    const code = `
      import { loadFfmpeg } from '${location.origin}/src/load.js';
      import { colourFilter, colourTables, complete, LOOKS } from '${location.origin}/src/edit.js';
      onmessage = async ({ data: blob }) => {
        try {
          const ff = await loadFfmpeg();
          const job = ff.openJob(blob, null, {
            parts: [{ startUs: 0, endUs: 1, speed: 1 }], video: true, audio: false,
            decodeOutside: true, encodeOutside: true, width: 512, height: 2, fpsNum: 25, fpsDen: 1,
            videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
          });
          const all = Uint8Array.from({ length: 256 }, (_, k) => k);
          const theirs = (filter) => {
            job.restart([{ startUs: 0, endUs: 1, speed: 1, videoFilters: filter }], '');
            for (const [k, { offset, stride }] of job.frame('yuv420p', 512, 2).entries()) {
              for (const row of k === 0 ? [0, stride] : [0]) {
                for (let x = 0; x < (k === 0 ? 512 : 256); x += 256) ff.heap.set(all, offset + row + x);
              }
            }
            job.push(0, 1, 6, false, 2, 2);
            job.pushEnd();
            const f = job.pull();
            const out = new Uint8Array(768);
            f.planes.forEach(({ offset }, k) => out.set(ff.heap.subarray(offset, offset + 256), k * 256));
            return out;
          };
          const cases = [
            {},
            { brightness: 0, contrast: 1, saturation: 1, warmth: 0 },
            ...Object.keys(LOOKS).map((look) => ({ look })),
            { look: 'none', brightness: -1, contrast: 0, saturation: 0, warmth: -1 },
            { look: 'none', brightness: 1, contrast: 2, saturation: 2, warmth: 1 },
            { look: 'film', brightness: -0.37, contrast: 1.43, saturation: 0.72, warmth: 0.65 },
            { look: 'mono', brightness: 0.25, contrast: 1.85, saturation: 1.5, warmth: -0.8 },
            { look: 'fade', brightness: 0.12, contrast: 0.45, saturation: 0.35, warmth: 0.4 },
            { look: 'warm', brightness: -0.6, contrast: 1.2, saturation: 1.9, warmth: 0.95 },
            { look: 'cool', brightness: 0.85, contrast: 0.15, saturation: 1.33, warmth: -0.95 },
          ];
          let checked = 0;
          const mismatches = [];
          for (const edit of cases) {
            const [part] = complete(edit, 1e6).parts;
            const filter = colourFilter(part);
            const mine = colourTables(part);
            if ((filter === null) !== (mine === null)) { mismatches.push({ edit, nullDiff: true }); continue; }
            if (filter === null) continue;
            const them = theirs(filter);
            for (let k = 0; k < 768; k++) {
              if (them[k] !== mine[k]) {
                mismatches.push({ edit, k, mine: mine[k], them: them[k] });
                break;
              }
            }
            checked++;
          }
          job.close();
          postMessage({ ok: true, checked, mismatches });
        } catch (e) {
          postMessage({ ok: false, error: e.stack || String(e) });
        }
      };
    `;
    const w = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
    return await new Promise((resolve, reject) => {
      w.onmessage = ({ data }) => { w.terminate(); data.ok ? resolve(data) : reject(new Error(data.error)); };
      w.onerror = (e) => { w.terminate(); reject(new Error(e.message || 'worker error')); };
      w.postMessage(blob);
    });
  });
  assert.ok(r.checked >= 10, `checked=${r.checked}`);
  assert.deepEqual(r.mismatches, []);
});

test('push reads format-less pictures through OffscreenCanvas with copyTo fallback', async () => {
  const r = await page.run(async () => {
    const { push } = await import('/src/transcode.js');
    // Real VideoFrame with a non-zero visibleRect crop (x=2, y=1, 2x2 inside 6x4) and distinct pixels.
    const raw = new Uint8Array(6 * 4 * 4);
    for (let y = 0; y < 4; y++) {
      for (let x = 0; x < 6; x++) {
        const i = (y * 6 + x) * 4;
        raw[i] = 20 + x * 30;
        raw[i + 1] = 40 + y * 50;
        raw[i + 2] = 60 + (x + y) * 15;
        raw[i + 3] = 255;
      }
    }
    const vf = new VideoFrame(raw, {
      format: 'RGBA',
      codedWidth: 6,
      codedHeight: 4,
      visibleRect: { x: 2, y: 1, width: 2, height: 2 },
      displayWidth: 4,
      displayHeight: 2,
      timestamp: 0,
    });
    try {
      const expected = new Uint8Array(16);
      await vf.copyTo(expected, { format: 'RGBA', rect: vf.visibleRect });
      // Override format to null -> exercises real OffscreenCanvas drawImage + getImageData + padded stride.
      let copyCalls = 0;
      const origCopyTo = vf.copyTo.bind(vf);
      Object.defineProperty(vf, 'format', { value: null, configurable: true });
      Object.defineProperty(vf, 'copyTo', {
        value: async (buf, opts) => { copyCalls++; return origCopyTo(buf, opts); },
        configurable: true,
      });
      const heap = new Uint8Array(96);
      const pushed = [];
      const job = {
        frame: (fmt, w, h) => (fmt === 'rgba' && w === 2 && h === 2 ? [{ offset: 8, stride: 12 }] : []),
        push: (...args) => pushed.push(args),
      };
      const scratch = {};
      await push({ heap }, job, vf, 1000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, scratch);
      const canvasRows = [...heap.subarray(8, 16), ...heap.subarray(20, 28)];
      // Fallback path: when OffscreenCanvas is unavailable, falls back cleanly to copyTo.
      const savedOC = globalThis.OffscreenCanvas;
      const heap2 = new Uint8Array(96);
      const pushed2 = [];
      globalThis.OffscreenCanvas = undefined;
      try {
        await push(
          { heap: heap2 },
          { frame: () => [{ offset: 8, stride: 12 }], push: (...args) => pushed2.push(args) },
          vf, 2000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, {},
        );
      } finally {
        globalThis.OffscreenCanvas = savedOC;
      }
      const fallbackRows = [...heap2.subarray(8, 16), ...heap2.subarray(20, 28)];
      // Context-lost fallback: if the 2D canvas context loses GPU backing during draw/readback and returns zeros
      // without throwing, readViaCanvas must detect isContextLost() and fall back to copyTo (no silent black frame).
      const heap3 = new Uint8Array(96);
      const lostScratch = {
        canvas: { width: 2, height: 2 },
        ctx: {
          lost: false,
          isContextLost() { return this.lost; },
          drawImage() {},
          getImageData() {
            this.lost = true;
            return { data: new Uint8ClampedArray(16) }; // all zeros, no throw
          },
        },
      };
      await push(
        { heap: heap3 },
        { frame: () => [{ offset: 8, stride: 12 }], push: () => {} },
        vf, 3000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, lostScratch,
      );
      const lostRows = [...heap3.subarray(8, 16), ...heap3.subarray(20, 28)];
      const lostCleared = lostScratch.ctx === null && lostScratch.canvas === null;
      // Context already lost before draw: recreated canvas must also be rejected if still lost.
      const heap4 = new Uint8Array(96);
      globalThis.OffscreenCanvas = class {
        constructor(w, h) { this.width = w; this.height = h; }
        getContext() { return { isContextLost: () => true, drawImage() { throw new Error('must not draw'); } }; }
      };
      try {
        await push(
          { heap: heap4 },
          { frame: () => [{ offset: 8, stride: 12 }], push: () => {} },
          vf, 4000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, {},
        );
      } finally {
        globalThis.OffscreenCanvas = savedOC;
      }
      const preLostRows = [...heap4.subarray(8, 16), ...heap4.subarray(20, 28)];
      return {
        copyCalls, canvasRows, fallbackRows, lostRows, lostCleared, preLostRows,
        expected: [...expected], pushed: pushed[0], pushed2: pushed2[0],
      };
    } finally {
      vf.close();
    }
  });
  assert.equal(r.copyCalls, 3); // 0 on canvas path, 1 each on unavailable / post-read lost / pre-draw lost
  assert.deepEqual(r.canvasRows, r.expected);
  assert.deepEqual(r.fallbackRows, r.expected);
  assert.deepEqual(r.lostRows, r.expected);
  assert.equal(r.lostCleared, true);
  assert.deepEqual(r.preLostRows, r.expected);
  // (that of Chrome has all its blue)
  assert.deepEqual(r.pushed, [1000, 33333, 0, true, 1, 1, false]);
  assert.deepEqual(r.pushed2, [2000, 33333, 0, true, 1, 1, false]);
});

// How much of the light of red, green and blue is in each matrix, by FFmpeg's numbers.
const LIGHT = { 1: [0.2126, 0.7152, 0.0722], 5: [0.299, 0.587, 0.114], 6: [0.299, 0.587, 0.114], 7: [0.212, 0.701, 0.087], 9: [0.2627, 0.678, 0.0593] };

test('an export has the colours of the file in its own matrix, to the last step', async () => {
  // Fields of 16 pixels, each in one colour that is in both matrices; the light changes from pixel to pixel.
  const fields = [];
  for (const u of [90, 112, 128, 144, 166]) for (const v of [90, 112, 128, 144, 166]) fields.push([u, v]);
  const cases = [[5, 720], [6, 720], [7, 720], [9, 720], [1, 720], [1, 360], [5, 360], [9, 360]];
  const found = await withFfmpeg('mpeg4.mp4', `(ff, blob, config) => ${JSON.stringify(cases)}.map(([matrix, height]) => {
    const fields = ${JSON.stringify(fields)};
    const width = fields.length * 16 + 2;
    const output = { size: 0, read: () => 0, write(data, at) { this.size = Math.max(this.size, at + data.length); } };
    const job = ff.openJob(blob, output, { ...config, decodeOutside: true, videoFilters: '', videoBitRate: 1e6, width, height,
      parts: [{ startUs: 0, endUs: 1e6, speed: 1, videoFilters: 'scale=' + width + ':' + height + ':out_range=tv,format=yuv420p' }] });
    const [y, ...colours] = job.frame('yuv420p', width, height);
    const field = (x) => fields[Math.min(x >> 4, fields.length - 1)];
    for (let row = 0; row < height; row++) for (let x = 0; x < width; x++) ff.heap[y.offset + row * y.stride + x] = 110 + ((x + row) % 32);
    colours.forEach((c, i) => { for (let row = 0; row < height / 2; row++) for (let x = 0; x < width / 2; x++) ff.heap[c.offset + row * c.stride + x] = field(x * 2)[i]; });
    job.push(0, 1e6, matrix, false, 2, 2);
    job.pushEnd();
    const f = job.pull();
    const row = height / 2;
    const out = fields.map((_, i) => [4, 9].map((x) => [f.planes[0].offset + row * f.planes[0].stride + i * 16 + x, ...f.planes.slice(1).map((c) => c.offset + (row / 2) * c.stride + i * 8 + (x >> 1))].map((at) => ff.heap[at])));
    job.close();
    return out;
  })`);
  cases.forEach(([matrix, height], n) => {
    const [from, to] = [LIGHT[matrix], LIGHT[height >= 720 ? 1 : 6]];
    fields.forEach(([u, v], i) => [4, 9].forEach((x, k) => {
      const light = (110 + ((i * 16 + x + height / 2) % 32) - 16) / 219;
      const red = light + (2 * (1 - from[0]) * (v - 128)) / 224;
      const blue = light + (2 * (1 - from[2]) * (u - 128)) / 224;
      const green = (light - from[0] * red - from[2] * blue) / from[1];
      const now = to[0] * red + to[1] * green + to[2] * blue;
      const wanted = [16 + 219 * now, 128 + (112 * (blue - now)) / (1 - to[2]), 128 + (112 * (red - now)) / (1 - to[0])];
      wanted.forEach((value, c) => assert.ok(Math.abs(found[n][i][k][c] - value) < 0.55, `matrix ${matrix}, ${height} lines, ${[u, v]}: ${found[n][i][k]} for ${wanted}`));
    }));
  });
});

test('a film without colours keeps its light, in either range', async () => {
  const found = await withFfmpeg('mpeg4.mp4', `(ff, blob, config) => [['gray', false], ['gray', true], ['gray10le', false], ['gray12le', false]].map(([format, full]) => {
    const [width, height] = [440, 720];
    const output = { size: 0, read: () => 0, write(data, at) { this.size = Math.max(this.size, at + data.length); } };
    const job = ff.openJob(blob, output, { ...config, decodeOutside: true, videoFilters: '', videoBitRate: 1e6, width, height,
      parts: [{ startUs: 0, endUs: 1e6, speed: 1, videoFilters: 'scale=' + width + ':' + height + ':out_range=tv,format=yuv420p' }] });
    const [y] = job.frame(format, width, height);
    const up = { gray: 0, gray10le: 2, gray12le: 4 }[format];
    // The light goes from 16 to 235 in steps of one, each two pixels wide.
    for (let row = 0; row < height; row++) for (let x = 0; x < width; x++) {
      const light = (16 + Math.min(x >> 1, 219)) << up;
      const at = y.offset + row * y.stride + (up ? 2 * x : x);
      ff.heap[at] = light & 255;
      if (up) ff.heap[at + 1] = light >> 8;
    }
    job.push(0, 1e6, 2, full, 2, 2);
    job.pushEnd();
    const { planes } = job.pull();
    const line = (p, n) => [...ff.heap.subarray(planes[p].offset + 100 * planes[p].stride, planes[p].offset + 100 * planes[p].stride + n)];
    const out = [full, line(0, width), line(1, width / 2), line(2, width / 2)];
    job.close();
    return out;
  })`);
  for (const [full, light, ...colours] of found) {
    light.forEach((value, x) => {
      const was = 16 + Math.min(x >> 1, 219);
      const wanted = full ? 16 + (was * 219) / 255 : was;
      assert.ok(Math.abs(value - wanted) <= 1, `${full}, pixel ${x}: ${value} for ${wanted}`);
    });
    assert.ok(colours.flat().every((value) => value === 128), `${full}`);
  }
});

// H.264 and HEVC store both sizes with more lines than are shown, which must not come out.
test('1920x1080 and HEVC keep their size, their pictures and the order of these', async () => {
  for (const [name, codec, width, height, count] of [[(await fullHdFile()).path, 'h264', 1920, 1080, 15], [join(dir, 'hevc.mp4'), 'hevc', 160, 90, 10]]) {
    const pictures = async (path) => (await ffmpeg('-i', path, '-vf', 'scale=out_range=pc,format=rgb24', '-f', 'rawvideo', '-')).stdout;
    const wanted = await pictures(name);
    const size = width * height * 3;
    assert.equal(wanted.length, count * size);
    for (const by of ['browser', 'ffmpeg']) {
      const r = await exported(basename(name), `${codec}-again-${by}.mp4`, {}, {}, by);
      assert.deepEqual([r.video.width, r.video.height, r.video.nb_read_frames], [width, height, `${count}`], `${codec} by ${by}`);
      if (codec === 'h264' || by === 'ffmpeg') assert.equal(r.decodedBy, by);
      const found = await pictures(r.path);
      for (let i = 0; i < count; i++) {
        const [a, b] = [found, wanted].map((all) => all.subarray(i * size, (i + 1) * size));
        const last = size - width * 3 * 4;
        const off = [difference(a, b, 3), difference(a.subarray(last), b.subarray(last), 3)];
        const most = codec === 'h264' ? 1 : 3; // the next picture of the H.264 is only 3.2 away
        assert.ok(off[0] < most && off[1] < most, `${codec} by ${by}, picture ${i}: ${off} off, in all and in the last four lines`);
      }
    }
  }
});

test('an export at half the rate of the file copies no picture that is left out', async () => {
  await browserFile();
  const { copied, by } = await page.run(async () => {
    const engine = faulty();
    const canvas = { width: 640, height: 360 };
    const { file } = await (await engine.open(await bytes('h264.mp4'))).export({ parts: [{ startUs: 0, endUs: 2e6 }], canvas: { ...canvas, fps: 60 } });
    const before = (await engine.counts('exporter')).copied;
    const media = await engine.open(file);
    const { decodedBy } = await media.export({ canvas: { ...canvas, fps: 30 } });
    const { copied } = await engine.counts('exporter');
    engine.close();
    return { copied: copied - before, by: decodedBy };
  });
  assert.ok(by === 'browser' && copied >= 59 && copied <= 62, `${by}, ${copied} copied`);
});

// Each picture has its number in eight bars, black or white, the lowest bit first.
let counted;
const countedFiles = () => (counted ??= (async () => {
  for (const [rate, seconds] of [['30', 1], ['60', 1], ['60000/1001', 1.5], ['120', 1]]) {
    const name = `counted-${parseInt(rate) > 120 ? 'ntsc' : rate}`;
    await ffmpeg('-f', 'lavfi', '-i', `nullsrc=s=320x180:r=${rate}:d=${seconds},geq=lum='if(mod(floor(N/pow(2,floor(X/40))),2),235,16)':cb=128:cr=128`, '-c:v', 'mpeg4', '-q:v', '2', join(dir, `${name}-mpeg4.mp4`));
    await exported(`${name}-mpeg4.mp4`, `${name}.mp4`, {});
  }
  await ffmpeg('-i', join(dir, 'counted-60.mp4'), '-c', 'copy', join(dir, 'counted-60.mkv')); // its times are whole milliseconds
})());

for (const by of ['browser', 'ffmpeg']) {
  test(`a lower frame rate leaves out the same number of pictures each time, by ${by}`, async () => {
    await countedFiles();
    const half = { canvas: { width: 320, height: 180, fps: 30 } };
    const cases = [
      ['counted-60.mp4', half, range(0, 30).map((i) => 2 * i)],
      ['counted-60.mkv', half, range(0, 30).map((i) => 2 * i)],
      ['counted-ntsc.mp4', { canvas: { ...half.canvas, fps: 30000 / 1001 } }, range(0, 45).map((i) => 2 * i)],
      ['counted-120.mp4', half, range(0, 30).map((i) => 4 * i + 1)],
      // Cut at pictures of an odd number, and joined.
      ['counted-60.mp4', { ...half, parts: [[1, 21], [25, 45]].map(([from, until]) => ({ startUs: (from * S) / 60, endUs: (until * S) / 60 })) }, [...range(0, 10).map((i) => 2 * i + 1), ...range(0, 10).map((i) => 2 * i + 25)]],
      ['counted-30.mp4', { parts: [{ startUs: S / 30, endUs: (21 * S) / 30, speed: 2 }] }, range(0, 10).map((i) => 2 * i + 1)],
      ['counted-30.mp4', half, range(0, 30)],
      ['counted-30.mp4', { ...half, parts: [{ startUs: (7 * S) / 30, endUs: (20 * S) / 30 }] }, range(7, 20)],
    ];
    for (const [i, [name, edit, due]] of cases.entries()) {
      const { data, decodedBy, stills, played } = await runWithCard(async (name, edit, count, prefer) => {
        const engine = new Engine({ prefer });
        const media = await engine.open(await bytes(name));
        const canvas = new OffscreenCanvas(8, 1).getContext('2d', { willReadFrequently: true });
        const number = (picture) => {
          canvas.drawImage(picture, 0, 0, 8, 1);
          picture.close();
          return canvas.getImageData(0, 0, 8, 1).data.reduce((sum, v, at) => sum + (at % 4 === 0 && v > 127 ? 2 ** (at / 4) : 0), 0);
        };
        const { file, decodedBy, lengthUs } = await media.export(edit);
        const [stills, played] = [[], []];
        for (let i = 0; i < count; i++) stills.push(number(await media.frame(((i + 0.5) * lengthUs) / count, { edit })));
        await media.play(edit, { onPicture: (picture, us) => played.push([Math.floor((us * count) / lengthUs + 0.01), number(picture)]) }).done;
        const data = await base64(file);
        engine.close();
        return { data, decodedBy, stills, played };
      }, name, edit, due.length, by === 'ffmpeg' ? { decode: 'ffmpeg', encode: 'ffmpeg' } : { encode: 'ffmpeg' });
      const path = join(dir, `counted-out-${by}-${i}.mp4`);
      await writeFile(path, Buffer.from(data, 'base64'));
      const { stdout } = await ffmpeg('-i', path, '-vf', 'scale=8:1:flags=area,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
      const numbers = range(0, stdout.length / 8).map((i) => range(0, 8).reduce((sum, bit) => sum + (stdout[8 * i + bit] > 127 ? 2 ** bit : 0), 0));
      const what = `${name} ${JSON.stringify(edit)}`;
      assert.equal(decodedBy, by);
      assert.deepEqual(numbers, due, what);
      assert.deepEqual(stills, due, `${what}, each by itself`);
      assert.ok(played.length > 3, `${what}: ${played.length} played`);
      for (const [at, number] of played) assert.equal(number, due[at], `${what}: frame ${at} as it is played`);
    }
  });
}

test('a film with an average rate for which MPEG-4 has no number is exported by FFmpeg too, every picture at its time', async () => {
  // As phones film in the dark: about 25 pictures a second, each up to 20 ms late. MPEG-4 Part 2 divides a second into 65535 parts at most.
  await ffmpeg('-f', 'lavfi', '-i', "nullsrc=s=320x180:r=30:d=4,geq=lum='if(mod(floor(N/pow(2,floor(X/40))),2),235,16)':cb=128:cr=128,settb=1/30000,setpts='N*1190+mod(N*N*37,601)'",
    '-f', 'lavfi', '-i', 'sine=d=4.8', '-fps_mode', 'passthrough', '-enc_time_base', '1/30000', '-video_track_timescale', '30000', '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'aac', join(dir, 'uneven.mp4'));
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v', '-show_entries', 'packet=pts_time', '-of', 'csv=p=0', join(dir, 'uneven.mp4')]);
  const begins = stdout.trim().split('\n').map((time) => Number.parseFloat(time) * S);
  assert.equal(begins.length, 120);
  const { fpsNum, fpsDen, durationUs } = await page.run(async () => {
    const { info } = await load('uneven.mp4', 'ffmpeg');
    return { ...info.streams[info.video], durationUs: info.durationUs };
  });
  assert.ok(fpsNum > 65535 && Math.abs(fpsNum / fpsDen - 25) < 1, `${fpsNum}/${fpsDen}`);
  const title = { pixels: [80, 20], colour: 'rgb(255 0 0)', x: 0.1, y: 0.8, width: 0.25, height: 0.1, fromUs: S, untilUs: 1.5 * S };
  for (const [what, edit, options, rate = fpsNum / fpsDen, by = 'ffmpeg'] of [
    ['all of it', {}, { copy: 'never' }], ['with a title for half a second', {}, { overlays: [title] }], ['twice as fast', { parts: [{ startUs: 0, endUs: durationUs, speed: 2 }] }, {}],
    ['at 119.88', { canvas: { width: 320, height: 180, fps: 119.88 }, parts: [{ startUs: 0, endUs: S }] }, {}, 120000 / 1001],
    ['all of it, encoded by the browser', {}, { copy: 'never' }, fpsNum / fpsDen, 'browser'],
  ]) {
    const r = await exported('uneven.mp4', 'uneven-out.mp4', edit, options, by);
    assert.deepEqual([r.encodedBy, r.copied, r.video.codec_name], [by, false, by === 'ffmpeg' ? 'mpeg4' : 'h264'], what);
    const [num, den] = r.video.avg_frame_rate.split('/').map(Number);
    if (by === 'ffmpeg') assert.ok(num <= 65535 && Math.abs(num / den / rate - 1) < 1e-7, `${what}: ${num}/${den}`);
    else assert.deepEqual([num, den], [fpsNum, fpsDen], `${what}: only MPEG-4 needs another`);
    const { stdout } = await ffmpeg('-i', r.path, '-vf', 'crop=iw:ih/2:0:0,scale=8:1:flags=area,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
    const numbers = range(0, stdout.length / 8).map((i) => range(0, 8).reduce((sum, bit) => sum + (stdout[8 * i + bit] > 127 ? 2 ** bit : 0), 0));
    const { endUs = durationUs, speed = 1 } = edit.parts?.[0] ?? {};
    assert.ok(Math.abs(numbers.length / rate - endUs / speed / S) <= 0.5 / rate + 0.001, `${what}: ${numbers.length} pictures`);
    // The one that is there in the middle of a frame.
    assert.deepEqual(numbers, numbers.map((_, n) => begins.findLastIndex((us) => us / speed + LATER_US < ((n + 0.5) * S) / rate)), what);
  }
});

test('an export takes little longer because of the colours that the file names', async () => {
  await fullHdFile();
  // As a camera sees it: colours that hardly change, with some grain. Flat fields would hide how long the primaries take.
  await ffmpeg('-f', 'lavfi', '-i', 'gradients=s=1920x1080:r=30:d=0.5:c0=0x7a5a48:c1=0x4a6a88:c2=0x6a8a5a:c3=0xc8b8a0:nb_colors=4:seed=7:type=radial,format=yuv420p,noise=alls=4:allf=t',
    '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'soft-mpeg4.mp4'));
  await exported('soft-mpeg4.mp4', 'soft.mp4', {}, { videoBitRate: 2e7 });
  // Colours of P3 that BT.709 has not: each pixel of them is worked out by itself, the slow way.
  await ffmpeg('-f', 'lavfi', '-i', 'gradients=s=1920x1080:r=30:d=0.5:c0=0x00ff10:c1=0x10f000:c2=0xff1000:c3=0xf00020:nb_colors=4:seed=7:type=radial,format=yuv420p,noise=alls=8:allf=t',
    '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'vivid-mpeg4.mp4'));
  await exported('vivid-mpeg4.mp4', 'vivid.mp4', {}, { videoBitRate: 2e7 });
  const joined = { canvas: { width: 1920, height: 1080, fps: 30 } }; // where primaries are changed
  const named = {
    plain: ['full-hd', 1, 0], sd: ['full-hd', 5, 0], sdFull: ['full-hd', 5, 1], full: ['full-hd', 1, 1],
    soft: ['soft', 1, 0, 1, joined], p3: ['soft', 1, 0, 12, joined], vivid: ['vivid', 1, 0, 12, joined],
  };
  await Promise.all(Object.entries(named).map(([name, [file, matrix, full, primaries = 1]]) => ffmpeg('-i', join(dir, `${file}.mp4`), '-c', 'copy',
    '-bsf:v', `h264_metadata=colour_primaries=${primaries}:matrix_coefficients=${matrix}:video_full_range_flag=${full}`,
    '-colorspace', matrix === 5 ? 'bt470bg' : 'bt709', '-color_primaries', `${primaries}`, '-color_range', full ? 'pc' : 'tv', join(dir, `speed-${name}.mp4`))));
  // Each at its best of three, in turns, since the machine does other work too.
  const best = {};
  for (let i = 0; i < 3; i++) for (const [name, [, , , , edit = {}]] of Object.entries(named)) {
    const ms = await page.run(async (name, edit) => {
      const engine = faulty({});
      const media = await engine.open(await bytes(name));
      const { decodedBy } = await media.export(edit);
      const { ffmpegMs } = await engine.counts('exporter');
      engine.close();
      return decodedBy === 'browser' ? ffmpegMs : NaN;
    }, `speed-${name}.mp4`, edit);
    best[name] = Math.min(best[name] ?? Infinity, ms);
  }
  const what = `${JSON.stringify(best)} ms in FFmpeg`;
  for (const name of ['sd', 'sdFull', 'full']) assert.ok(best[name] < 4 * best.plain, what);
  // Not against `soft`, which is little but copying: how the two compare goes by the machine. A third to not quite a half on
  // those known; two thirds where all of P3 is worked out pixel by pixel.
  assert.ok(best.p3 < 0.58 * best.vivid, what);
});

// Files that have nothing in common: size, shape, rate, codec, colours, and sound or none.
let unlike;
const unlikeFiles = () => (unlike ??= (async () => {
  const at = (name) => join(dir, name);
  await Promise.all([
    browserFile(),
    ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=854x480:r=24:d=2', '-f', 'lavfi', '-i', 'aevalsrc=0.4*sin(2*PI*440*t):s=44100:d=2', '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'pcm_s16le', at('wide24.mkv')),
    ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=360x640:r=60:d=1.5', '-c:v', 'mpeg4', '-q:v', '2', at('tall60.mp4')),
  ]);
  return ['wide24.mkv', 'tall60.mp4', 'h264.mp4', 'hevc.mp4', 'hlg.webm'];
})());

const REEL = {
  canvas: { width: 640, height: 360, fps: 30 },
  parts: [
    { file: 1, startUs: 0, endUs: S }, // 0
    { file: 2, startUs: 0.25 * S, endUs: 1.25 * S, fit: 'whole' }, // 1
    { file: 3, startUs: 1.5 * S, endUs: 2.5 * S }, // 2
    { file: 1, startUs: 1 * S, endUs: 1.5 * S, look: 'film' }, // 3
    { file: 4, startUs: 0, endUs: 0.3 * S }, // 3.5
    { file: 3, startUs: 3 * S, endUs: 4 * S, speed: 2 }, // 3.8
    { file: 2, startUs: 0, endUs: 0.5 * S, zoom: 1.5, center: { x: 0.5, y: 0.2 } }, // 4.3
    { file: 5, startUs: 0, endUs: 0.2 * S }, // 4.8 to 5
  ],
};

/** Like `exported`, of several files, with single pictures of the same edit as RGBA. */
async function exportedReel(names, out, edit, { by = 'browser', times = [], ...options } = {}) {
  const { data, shown, ...result } = await page.run(async (names, edit, by, times, options) => {
    const medias = await Promise.all(names.map((name) => load(name, by)));
    const reel = engines[by].join(Object.fromEntries(medias.map((media, i) => [i + 1, media])));
    try {
      const { file, ...done } = await reel.export(edit, options);
      const shown = [];
      for (const t of times) shown.push(await base64(pixels(await reel.frame(t, { edit }))));
      return { ...done, plan: await reel.plan(edit, options), shown, data: await base64(file) };
    } finally {
      reel.close();
      for (const media of medias) await media.close();
    }
  }, names, edit, by, times, options);
  const path = join(dir, out);
  await writeFile(path, Buffer.from(data, 'base64'));
  const { stdout } = await run('ffprobe', ['-v', 'error', '-count_frames', '-show_streams', '-show_format', '-of', 'json', path]);
  const { streams } = JSON.parse(stdout);
  const find = (type) => streams.find((s) => s.codec_type === type);
  return { ...result, path, shown: shown.map((x) => Buffer.from(x, 'base64')), video: find('video'), audio: find('audio') };
}

for (const by of ['browser', 'ffmpeg']) {
  test(`files that have nothing in common are joined, by ${by}`, async () => {
    const names = await unlikeFiles();
    const numbers = [0, 13, 29, 30, 31, 59, 60, 61, 89, 90, 104, 105, 108, 113, 114, 120, 128, 129, 143, 144, 149];
    const r = await exportedReel(names, `joined-${by}.mp4`, REEL, { by, times: numbers.map((i) => (i * S) / 30 + 100) });
    const { video, audio } = r;
    assert.deepEqual([r.lengthUs, r.width, r.height, video.width, video.height, video.nb_read_frames, video.r_frame_rate], [5 * S, 640, 360, 640, 360, '150', '30/1']);
    assert.deepEqual([r.encodedBy, r.plan.encodedBy, r.plan.lengthUs], [by, by, 5 * S]);
    if (by === 'browser') assert.deepEqual([video.color_space, video.color_primaries, video.color_transfer, video.color_range], ['bt709', 'bt709', 'bt709', 'tv']);
    assert.deepEqual([audio.sample_rate, audio.channels], ['48000', 2]);
    const { stdout } = await ffmpeg('-i', r.path, '-vf', 'scale=out_range=pc,format=rgb24', '-f', 'rawvideo', '-');
    const one = 640 * 360 * 3;
    const frame = (i) => stdout.subarray(i * one, (i + 1) * one);
    const offs = numbers.map((number, i) => difference(r.shown[i], frame(number)));
    assert.ok(offs.every((off) => off < 8), `${offs.map((off, i) => `${numbers[i]}: ${off.toFixed(1)}`)}`);
    // The tall one stands between black bars, all of it.
    const column = (i, x) => {
      let sum = 0;
      for (let y = 0; y < 360; y++) for (let c = 0; c < 3; c++) sum += frame(i)[(y * 640 + x) * 3 + c];
      return sum / 360 / 3;
    };
    assert.ok([0, 100, 215, 424, 639].every((x) => column(45, x) < 3), `${[0, 100, 215, 424, 639].map((x) => column(45, x))}`);
    assert.ok([222, 320, 417].every((x) => column(45, x) > 40), `${[222, 320, 417].map((x) => column(45, x))}`);
    // The sound is there where the file has some, as loud as in it, and silent elsewhere, for as long as the pictures.
    const left = (await ffmpeg('-i', r.path, '-af', 'pan=mono|c0=c0', '-f', 'f32le', '-')).stdout;
    const wave = new Float32Array(left.buffer.slice(left.byteOffset, left.byteOffset + left.length));
    assert.ok(Math.abs(wave.length - 5 * 48000) <= 1024, `${wave.length} samples`);
    const loud = (from, to) => {
      const piece = wave.subarray(Math.round(from * 48000), Math.round(to * 48000));
      return Math.sqrt((2 * piece.reduce((sum, x) => sum + x * x, 0)) / piece.length);
    };
    for (const [from, to, is] of [[0.05, 0.95, 0.4], [1.02, 1.98, 0], [2.05, 2.95, 0.4], [3.05, 3.45, 0.4], [3.52, 3.78, 0], [3.9, 4.2, 0.4], [4.32, 4.98, 0]]) {
      assert.ok(Math.abs(loud(from, to) - is) < 0.03, `${loud(from, to)} loud from ${from} to ${to} s instead of ${is}`);
    }
  });

  // Alone, with music that is too loud for it, and so from the middle of the first file, as after a pause.
  for (const [how, under, fromUs] of [['', false, 0], [' with music', true, 0], [' with music, from the middle', true, 0.7 * S]]) test(`joined files play on where they meet${how}, by ${by}`, async () => {
    const names = await unlikeFiles();
    await ffmpeg('-f', 'lavfi', '-i', 'aevalsrc=0.95*sin(2*PI*t*1000):s=44100:d=9', join(dir, 'loud-seam.wav'));
    const r = await page.run(async (names, edit, by, under, fromUs) => {
      const medias = await Promise.all(names.map((name) => load(name, by)));
      const reel = engines[by].join(Object.fromEntries(medias.map((media, i) => [i + 1, media])));
      const sounds = under && (await opened([{ name: 'loud-seam.wav', volume: 1.54 }], by));
      const pieces = [];
      const { start } = AudioBufferSourceNode.prototype;
      AudioBufferSourceNode.prototype.start = function (when, offset) {
        const wave = this.buffer.getChannelData(0);
        pieces.push({ from: when - offset, until: when - offset + this.buffer.duration, late: offset > 0, peak: wave.reduce((most, x) => Math.max(most, Math.abs(x)), 0) });
        return start.call(this, when, offset);
      };
      try {
        const [at, states] = [[], []];
        const playback = reel.play(edit, { fromUs, ...(under && { sounds }), onState: (state) => states.push(state === 'waiting' ? `waiting at ${Math.round(playback.positionUs / 1000)}` : state), onPicture: (picture, us, { width }) => (at.push([us, width, performance.now()]), picture.close()) });
        const how = await playback.done;
        return { how, at, states, peaks: pieces.map((p) => p.peak), late: pieces.some((p) => p.late), gaps: pieces.filter((p, i) => i > 0 && Math.abs(p.from - pieces[i - 1].until) > 1e-6).length, seconds: pieces.at(-1).until - pieces[0].from };
      } finally {
        AudioBufferSourceNode.prototype.start = start;
        reel.close();
        for (const media of medias) await media.close();
      }
    }, names, REEL, by, under, fromUs);
    assert.deepEqual([r.how, r.states, r.late, r.gaps], ['ended', ['playing', 'ended'], false, 0], `pictures at ${r.at.slice(-20).map(([us, , ms]) => `${us / 1000 | 0}/${ms | 0}`)}`);
    assert.ok(Math.abs(r.seconds - 5 + fromUs / S) < 1e-4, `${r.seconds} s of sound`);
    const us = r.at.map(([at]) => at);
    const longest = us.slice(1).reduce((most, at, i) => Math.max(most, at - us[i]), 0);
    assert.ok(us[0] <= fromUs && us[0] > fromUs - 0.1 * S && us.at(-1) > 4.9 * S && longest < 0.25 * S && us.length > (fromUs ? 48 : 60), `${us.length} pictures, at most ${longest} us apart`);
    if (under) assert.ok(r.peaks.every((peak) => peak > 0.5 && peak < 0.708), `peaks ${r.peaks.map((peak) => peak.toFixed(3))}`);
  });
}

// Of other shapes, rates and colours, which the browser decodes: BT.601 lying, BT.601 standing with 60 pictures a second, BT.709.
let drawable;
const drawableFiles = () => (drawable ??= (async () => {
  await unlikeFiles(); // an engine makes one export at a time
  await tallFile();
  await exported('tall60.mp4', 'tall60-h264.mp4', {});
  return ['h264.mp4', 'tall60-h264.mp4', 'tall.mp4'];
})());

test('joined files are drawn on the graphics card as FFmpeg makes them, with their bars and in one kind of colours', async () => {
  const names = await drawableFiles();
  const part = (file, more) => ({ file, startUs: 0.5 * S, endUs: 1.4 * S, ...more });
  const cases = [
    [part(1)], [part(2)], [part(3)],
    [part(2, { fit: 'whole' })], [part(2, { fit: 'whole', look: 'fade' })], [part(1, { fit: 'whole' }), { aspect: 1 }], [part(2, { fit: 'whole', zoom: 1.3, center: { x: 0.3, y: 0.6 } })],
    [part(2, { fit: 'whole', tilt: 9 })], [part(2, { fit: 'whole' }), { rotate: 1 }], [part(1, { fit: 'whole' }), { rotate: 1, flip: true }], [part(2, { fit: 'whole', zoom: 5, center: { x: 0, y: 0.5 } })],
    [part(1, { look: 'warm' })], [part(3, { look: 'film', saturation: 1.6 })],
    ...[part(1), part(2, { fit: 'whole' }), part(2, { fit: 'whole', tilt: 9 }), part(3, { zoom: 1.3 })].map((one) => [one, { zooms: [{ ...NEARER, easeUs: 1e6 }] }]),
  ].map(([one, more]) => ({ canvas: { width: 640, height: 360, fps: 30 }, parts: [part(3), one], ...more }));
  const r = await runWithCard(async (names, cases) => {
    const engines = ['card', 'ffmpeg'].map((draw) => faulty({ draw }));
    const reels = [];
    for (const engine of engines) {
      const files = {};
      for (const [i, name] of names.entries()) files[i + 1] = await engine.open(await bytes(name));
      reels.push(engine.join(files));
    }
    const offs = [];
    for (const edit of cases) {
      const [x, y] = await Promise.all(reels.map(async (reel) => new Uint8Array(await pixels(await reel.frame(1.25e6, { edit })).arrayBuffer())));
      let sum = 0;
      for (let i = 0; i < x.length; i++) sum += Math.abs(x[i] - y[i]);
      offs.push(x.length === y.length ? (sum / x.length) * (4 / 3) : Infinity);
    }
    const played = [];
    const how = await reels[0].play({ canvas: cases[0].canvas, parts: cases.slice(1, 5).map((edit) => edit.parts[1]) }, { onPicture: (picture, us) => (played.push(us), picture.close()) }).done;
    const counts = [await engines[0].counts('screen'), await engines[1].counts('screen'), await engines[0].counts('player')];
    engines.forEach((engine) => engine.close());
    return { offs, how, played: played.length, counts };
  }, names, cases);
  // As above, FFmpeg has the colours of a picture that is made smaller at half its size.
  r.offs.forEach((off, i) => assert.ok(off < (cases[i].parts[1].file === 3 ? 3.5 : 1.5), `${JSON.stringify(cases[i])}: the pictures differ by ${off}`));
  const [card, ff, player] = r.counts;
  assert.deepEqual([card.copied, card.drawn, ff.drawn, r.how, player.copied], [0, cases.length, 0, 'ended', 0]);
  assert.ok(r.played > 3 && player.drawn >= r.played, `${r.played} of ${player.drawn}`);
});

test('a blurred picture lies behind one of another shape, the same on the graphics card, while it plays and in an export', async () => {
  await drawableFiles();
  await browserFile();
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=720x576:r=25:d=1', '-vf', 'scale=out_color_matrix=smpte170m:out_range=tv,format=yuv420p,setparams=color_primaries=bt470bg:color_trc=bt709:colorspace=bt470bg', '-c:v', 'ffv1', join(dir, 'pal.mkv'));
  await exported('pal.mkv', 'pal.mp4', {});
  // Its colours are all within RGB: others are cut off there before they are blurred on the card, and after that by FFmpeg.
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=1280x720:r=25:d=1', '-vf', 'scale=out_color_matrix=bt709:out_range=tv,format=yuv420p', '-colorspace', 'bt709', '-color_range', 'tv', '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'hd-mpeg4.mp4'));
  await exported('hd-mpeg4.mp4', 'hd.mp4', {});
  const names = ['h264.mp4', 'tall60-h264.mp4', 'hd.mp4', 'pal.mp4', 'hlg.webm'];
  const [lying, standing] = [{ width: 640, height: 360, fps: 25 }, { width: 360, height: 640, fps: 25 }];
  const seenFrom = (x, y, width) => ({ zooms: [{ fromUs: 0, untilUs: 0.8 * S, x, y, width }] });
  const cases = [
    [lying, 2], [standing, 1], [standing, 3], [standing, 4], [standing, 5], [lying, 2, {}, { rotate: 1, flip: true }], [standing, 1, {}, { rotate: 3 }], [standing, 1, { zoom: 1.5, center: { x: 0.3, y: 0.5 } }],
    [lying, 2, { tilt: 10 }], [standing, 3, { tilt: -10, zoom: 1.2 }], [standing, 3, { look: 'film', saturation: 1.5 }], [standing, 3, { zoom: 4, center: { x: 0.4, y: 0 } }],
    [lying, 2, {}, seenFrom(0.1, 0.4, 0.6)], [standing, 1, {}, seenFrom(0.2, 0.1, 0.5)], [standing, 3, { tilt: -10 }, { rotate: 2, ...seenFrom(0.3, 0.2, 0.7) }], [standing, 5, {}, seenFrom(0, 0.1, 0.6)],
  ].map(([canvas, file, own, more]) => ({ canvas, parts: [{ file, startUs: 0, endUs: 0.8 * S, fit: 'blur', ...own }], ...more }));
  const r = await runWithCard(async (names, cases) => {
    const read = async (picture) => new Uint8Array(await pixels(picture).arrayBuffer());
    const all = [];
    const reels = [];
    const engines = ['card', 'ffmpeg', 'card', 'ffmpeg'].map((draw) => faulty({ draw }));
    const isHdr = (file) => names[file - 1] === 'hlg.webm';
    for (const [n, engine] of engines.entries()) {
      if (n > 1) engine.fail('screen', { fault: 'surface' }); // or HDR is not drawn on the card
      const files = {};
      for (const [i, name] of names.entries()) if (isHdr(i + 1) === n > 1) files[i + 1] = await engine.open(await bytes(name));
      reels.push(engine.join(files));
    }
    const at = 0.4e6;
    for (const edit of cases) {
      const with_ = (more) => ({ ...edit, parts: edit.parts.map((part) => ({ ...part, ...more })) });
      const seen = [];
      const [onCard, byFfmpeg] = isHdr(edit.parts[0].file) ? reels.slice(2) : reels;
      for (const [reel, one] of [[onCard, edit], [byFfmpeg, edit], [onCard, with_({ fit: 'whole' })], [byFfmpeg, with_({ fit: 'whole' })], [byFfmpeg, with_({ fit: 'whole', look: 'none', saturation: 1 })]]) seen.push(await read(await reel.frame(at, { edit: one })));
      const [card, ff, cardWhole, ffWhole, bars] = seen;
      const sums = { behind: 0, light: 0, card: 0, ff: 0, ways: 0, rim: 0 };
      let [inside, beside, worst, rim] = [0, 0, 0, 0];
      const width = edit.rotate % 2 ? edit.canvas.height : edit.canvas.width;
      const isBlack = (i) => Math.max(bars[i], bars[i + 1], bars[i + 2]) < 3;
      for (let i = 0; i < card.length; i += 4) {
        const isBar = isBlack(i);
        // Where the two meet, the browser takes the colours of both for each.
        if ([-2, 2, -2 * width, 2 * width].some((by) => i + by * 4 >= 0 && i + by * 4 < card.length && isBlack(i + by * 4) !== isBar)) {
          rim++;
          const [one, other] = [card, ff].map((from) => Math.max(from[i], from[i + 1], from[i + 2]));
          if (Math.min(one, other) < 8 && Math.max(one, other) > 40) sums.rim++;
          continue;
        }
        isBar ? beside++ : inside++;
        for (let c = i; c < i + 3; c++) {
          if (isBar) {
            sums.behind += Math.abs(card[c] - ff[c]) / 3;
            sums.light += ff[c] / 3;
            worst = Math.max(worst, Math.abs(card[c] - ff[c]));
          } else {
            sums.ways += Math.abs(cardWhole[c] - ffWhole[c]) / 3;
            sums.card += Math.abs(card[c] - cardWhole[c]) / 3;
            sums.ff += Math.abs(ff[c] - ffWhole[c]) / 3;
          }
        }
      }
      all.push({ share: beside / (card.length / 4), behind: sums.behind / beside, worst, light: sums.light / beside, rim: rim && sums.rim / rim, ways: inside && sums.ways / inside, card: inside && sums.card / inside, ff: inside && sums.ff / inside });
    }
    const off = (a, b) => a.reduce((sum, v, i) => sum + Math.abs(v - b[i]), 0) / a.length * (4 / 3);
    const moving = [];
    for (const edit of [cases[0], cases[1], cases[10]]) {
      let [played, us] = [null, 0];
      // Which pictures a slow machine leaves out, nobody knows.
      await reels[0].play(edit, { onPicture: (picture, now) => {
        if (played !== null || now < at / 2) return picture.close();
        [played, us] = [read(picture).finally(() => picture.close()), now];
      } }).done;
      const still = await read(await reels[0].frame(us, { edit }));
      const { file, copied } = await reels[0].export(edit, { videoBitRate: 8e6 });
      moving.push({ played: played && off(await played, still), exported: off(await read(await (await engines[0].open(file)).frame(us)), still), copied });
    }
    const counts = [await engines[0].counts('screen'), await engines[1].counts('screen')];
    engines.forEach((engine) => engine.close());
    return { all, moving, counts };
  }, names, cases);
  for (const [i, { share, behind, worst, light, rim, ways, card, ff }] of r.all.entries()) {
    const what = `${JSON.stringify(cases[i])}: ${JSON.stringify(r.all[i])}`;
    assert.ok(share > 0.2 && light > 40, what);
    // HDR is not quite the same on both ways to begin with.
    assert.ok(behind < (cases[i].parts[0].file === 5 ? Math.max(2, ways) : 2) && worst < 12, what);
    assert.ok(rim < 0.02, what); // nothing black is left between them
    assert.ok(card < 0.5 && ff < 0.5, what); // the picture itself is where it is with bars
  }
  assert.deepEqual([r.counts[0].copied, r.counts[1].drawn], [0, 0]);
  for (const { played, exported, copied } of r.moving) assert.ok(played !== null && played < 2 && exported < 4 && !copied, JSON.stringify(r.moving));
});

test('what lies behind comes from FFmpeg where the card has no room for it, and of a picture that is as thin as a line', async () => {
  await drawableFiles();
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=3840x16:r=25:d=0.4', '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'thin.mp4'));
  const r = await runWithCard(async (names) => {
    const read = async (picture) => new Uint8Array(await pixels(picture).arrayBuffer());
    const engines = ['card', 'ffmpeg'].map((draw) => faulty({ draw }));
    const reels = await Promise.all(engines.map(async (engine) => engine.join(Object.fromEntries(await Promise.all(names.map(async (name, i) => [i + 1, await engine.open(await bytes(name))]))))));
    const of = (file, size = { width: 360, height: 640 }) => ({ edit: { canvas: { ...size, fps: 25 }, parts: [{ file, startUs: 0, endUs: 0.2e6, fit: 'blur' }] } });
    engines[0].fail('screen', { fault: 'no-room' });
    const [full, wanted] = [await read(await reels[0].frame(0, of(1))), await read(await reels[1].frame(0, of(1)))];
    const { copied } = await engines[0].counts('screen');
    const thin = await read(await reels[1].frame(0, of(2, { width: 640, height: 640 })));
    engines.forEach((engine) => engine.close());
    const light = thin.reduce((sum, v, i) => sum + (i % 4 === 3 ? 0 : v), 0) / (thin.length * 0.75);
    return { isSame: full.length === wanted.length && full.every((v, i) => v === wanted[i]), copied, light };
  }, ['h264.mp4', 'thin.mp4']);
  assert.ok(r.isSame && r.copied > 0 && r.light > 40, JSON.stringify(r));
});

test('what lies behind is the picture under a Gaussian, in a size that covers all, with four fifths of its light', async () => {
  await tallFile();
  // FFmpeg's own filter for it, which the engine does without.
  const dark = (black) => `(val-${black})*0.8+${black}.5`;
  const { stdout: wanted } = await ffmpeg('-i', join(dir, 'tall.mp4'), '-frames:v', '1', '-vf', `scale=1706:960,format=yuv444p,gblur=sigma=${0.04 * 960}:steps=6,crop=540:960,lutyuv=y=${dark(16)}:u=${dark(128)}:v=${dark(128)}`, '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
  const made = await exportedReel(['tall.mp4'], 'behind.mp4', { canvas: { width: 540, height: 960, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: 0.2 * S, fit: 'blur' }] }, { videoBitRate: 40e6 });
  const { stdout: is } = await ffmpeg('-i', made.path, '-frames:v', '1', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
  assert.equal(is.length, (540 * 960 * 3) / 2);
  const off = [];
  for (let y = 0; y < 960; y++) if (y < 320 || y > 640) for (let x = 0; x < 540; x++) off.push(Math.abs(is[y * 540 + x] - wanted[y * 540 + x]));
  assert.ok(off.reduce((sum, v) => sum + v, 0) / off.length < 1.5 && off.reduce((most, v) => Math.max(most, v)) < 10, `${off.reduce((sum, v) => sum + v, 0) / off.length}, ${off.reduce((most, v) => Math.max(most, v))}`);
});

test('one colour is as dark behind the picture on the screen as in an export, also one beyond what a screen can show', async () => {
  // Y, U and V, by BT.709. The last three are the red, green and blue of BT.601, as of a file that says the wrong matrix.
  const colours = [[63, 102, 240], [173, 42, 26], [32, 240, 118], [235, 128, 128], [126, 128, 128], [81, 90, 240], [145, 54, 34], [41, 240, 110]];
  await Promise.all(colours.map(async ([y, u, v], i) => {
    await ffmpeg('-f', 'lavfi', '-i', `color=c=black:s=640x360:r=25:d=0.4,format=yuv420p,lutyuv=y=${y}:u=${u}:v=${v},setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709:range=tv`, '-c:v', 'ffv1', join(dir, `one-${i}.mkv`));
  }));
  for (const i of colours.keys()) await exported(`one-${i}.mkv`, `one-${i}.mp4`, {});
  const inRgb = ([y, u, v]) => {
    const [light, b, r] = [(y - 16) / 219, (1.8556 * (u - 128)) / 224, (1.5748 * (v - 128)) / 224];
    return [light + r, light - (0.2126 * r + 0.0722 * b) / 0.7152, light + b].map((x) => 255 * Math.min(1, Math.max(0, x)));
  };
  const seen = await runWithCard(async (names) => {
    const engines = ['card', 'ffmpeg'].map((draw) => faulty({ draw }));
    const beside = async (picture) => [...new Uint8Array(await pixels(picture).arrayBuffer()).subarray((60 * 180 + 90) * 4, (60 * 180 + 90) * 4 + 3)];
    const edit = { canvas: { width: 180, height: 320, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: 0.32e6, fit: 'blur' }] };
    const all = [];
    for (const name of names) {
      const reels = [];
      for (const engine of engines) reels.push(engine.join({ 1: await engine.open(await bytes(name)) }));
      const drawn = [];
      for (const reel of reels) drawn.push(await beside(await reel.frame(0.16e6, { edit })));
      const { file } = await reels[0].export(edit, { videoBitRate: 8e6 });
      all.push([...drawn, await beside(await (await engines[0].open(file)).frame(0.16e6))]);
    }
    const { drawn } = await engines[0].counts('screen');
    engines.forEach((engine) => engine.close());
    return { all, drawn };
  }, colours.map((_, i) => `one-${i}.mp4`));
  assert.ok(seen.drawn > 0); // or both ways were FFmpeg's
  for (const [i, ways] of seen.all.entries()) {
    const wanted = inRgb(colours[i]).map((x) => x * 0.8);
    // The files are H.264, of 8 bits: each may be a step off, which is two of red or blue.
    for (const [n, rgb] of ways.entries()) assert.ok(rgb.every((x, c) => Math.abs(x - wanted[c]) <= (n < 2 ? 3 : 4)), `${colours[i]}: ${JSON.stringify(ways)} for ${wanted.map(Math.round)}`);
    assert.ok(ways[0].every((x, c) => Math.abs(x - ways[1][c]) <= 2), `${colours[i]}: ${JSON.stringify(ways)}`);
  }
});

test('one colour stays the same one in joined files, whichever matrix each of them has', async () => {
  const colour = [200, 60, 40]; // which is another one when BT.601 is taken for BT.709, by up to 20
  for (const [name, size, matrix] of [['small', '640x360', 'smpte170m'], ['big', '1280x720', 'bt709']]) {
    await ffmpeg('-f', 'lavfi', '-i', `color=c=0xc83c28:s=${size}:r=25:d=1`, '-c:v', 'ffv1', '-pix_fmt', 'gbrp', join(dir, `flat-${name}.mkv`));
    const { video } = await exported(`flat-${name}.mkv`, `flat-${name}.mp4`, {});
    assert.equal(video.color_space, matrix);
  }
  for (const by of ['browser', 'ffmpeg']) {
    const parts = [1, 2, 1].map((file) => ({ file, startUs: 0, endUs: 0.4 * S }));
    const r = await exportedReel(['flat-small.mp4', 'flat-big.mp4'], `flat-${by}.mp4`, { canvas: { width: 640, height: 360, fps: 25 }, parts }, { by, times: [0.2 * S, 0.6 * S, S] });
    const { stdout } = await ffmpeg('-i', r.path, '-vf', 'crop=2:2:320:180,scale=out_range=pc,format=rgb24', '-f', 'rawvideo', '-');
    assert.equal(stdout.length, 30 * 12);
    const seen = [5, 15, 25].map((i) => [...stdout.subarray(i * 12, i * 12 + 3)]);
    const shown = r.shown.map((rgba) => [...rgba.subarray((180 * 640 + 320) * 4, (180 * 640 + 320) * 4 + 3)]);
    for (const rgb of [...seen, ...shown]) assert.ok(rgb.every((x, i) => Math.abs(x - colour[i]) <= 5), `${by}: ${JSON.stringify({ seen, shown })}`);
  }
});

test('joined files have the same changed colours in a still, while they play and in an export, whichever matrix each has', async () => {
  // Far from grey, so that a change of the colours in another matrix gives other ones: by up to 20.
  const colour = [20, 180, 40];
  const flat = (name, size, matrix, format, codec, args = [], rgb = colour, primaries = 'bt709') => ffmpeg('-f', 'lavfi', '-i',
    `color=c=0x${Buffer.from(rgb).toString('hex')}:s=${size}:r=25:d=1,format=gbrp,scale=out_color_matrix=${matrix}:out_range=tv:flags=accurate_rnd+full_chroma_int,format=${format}${codec === 'ffv1' ? `,setparams=color_primaries=${primaries}:color_trc=bt709` : ''}`,
    '-c:v', codec, ...(codec === 'mpeg4' ? ['-q:v', '2'] : []), ...args, join(dir, name));
  const named = (matrix) => ['-colorspace', matrix, '-color_range', 'tv'];
  // Of the primaries of BT.2020, of P3 (many a phone's film that is not HDR) and of PAL.
  const others = {
    wide: { rgb: [165, 159, 122], to709: [[1.6605, -0.5876, -0.0728], [-0.1246, 1.1329, -0.0083], [-0.0182, -0.1006, 1.1187]] },
    p3: { rgb: [184, 128, 93], to709: [[1.2249, -0.2249, 0], [-0.0421, 1.0421, 0], [-0.0196, -0.0786, 1.0983]] },
    pal: { rgb: [98, 162, 63], to709: [[1.044, -0.044, 0], [0, 1, 0], [0, 0.0118, 0.9882]] },
  };
  const light = (x) => (x <= 0.04045 ? x / 12.92 : ((x + 0.055) / 1.055) ** 2.4);
  // What BT.709's have to be for the colour that `name` really has: 8 bits are up to 1.5 off, and new primaries make that more.
  const inside = async (name, { to709 }, [r, b]) => {
    const { stdout } = await ffmpeg('-i', join(dir, name), '-frames:v', '1', '-vf', 'crop=2:2:320:180', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
    const [y, u, v] = [(stdout[0] - 16) / 219, (stdout[4] - 128) / 224, (stdout[5] - 128) / 224];
    const [red, blue] = [y + 2 * (1 - r) * v, y + 2 * (1 - b) * u];
    const rgb = [red, (y - r * red - b * blue) / (1 - r - b), blue].map(light);
    return to709.map((row) => 255 * (1.055 * row.reduce((sum, x, i) => sum + x * rgb[i], 0) ** (1 / 2.4) - 0.055));
  };
  await Promise.all([
    flat('tint-601.mkv', '640x360', 'smpte170m', 'yuv420p', 'ffv1', named('smpte170m')),
    flat('tint-709.mkv', '1280x720', 'bt709', 'yuv420p', 'ffv1', named('bt709')),
    flat('tint-unnamed.mp4', '640x360', 'smpte170m', 'yuv420p', 'mpeg4'),
    flat('tint-deep.mkv', '640x360', 'smpte170m', 'yuv422p10le', 'ffv1', named('smpte170m')),
    flat('tint-2020.mkv', '640x360', 'bt2020', 'yuv420p10le', 'ffv1', named('bt2020nc')),
    flat('tint-wide.mkv', '640x360', 'bt2020', 'yuv420p', 'ffv1', named('bt2020nc'), others.wide.rgb, 'bt2020'),
    flat('tint-p3.mkv', '640x360', 'bt709', 'yuv420p', 'ffv1', named('bt709'), others.p3.rgb, 'smpte432'),
    flat('tint-pal.mkv', '640x360', 'smpte170m', 'yuv420p', 'ffv1', named('bt470bg'), others.pal.rgb, 'bt470bg'),
    flat('tint-240.mkv', '640x360', 'smpte240m', 'yuv420p', 'ffv1', named('smpte240m')),
    ffmpeg('-f', 'lavfi', '-i', `color=c=0x${Buffer.from(colour).toString('hex')}:s=640x360:r=25:d=1`, '-c:v', 'ffv1', '-pix_fmt', 'gbrp', join(dir, 'tint-rgb.mkv')),
  ]);
  // With bits enough: the encoder of a Mac that encodes other films meanwhile leaves such a flat colour a step off with few of them.
  const enough = { videoBitRate: 6e6 };
  await exported('tint-601.mkv', 'tint-601.mp4', {}, enough);
  await exported('tint-709.mkv', 'tint-709.mp4', {}, enough);
  const own = {
    'tint-wide.mkv': await inside('tint-wide.mkv', others.wide, [0.2627, 0.0593]),
    'tint-p3.mkv': await inside('tint-p3.mkv', others.p3, [0.2126, 0.0722]),
    'tint-pal.mkv': await inside('tint-pal.mkv', others.pal, [0.299, 0.114]),
  };
  await ffmpeg('-display_rotation', '90', '-i', join(dir, 'tint-601.mp4'), '-c', 'copy', join(dir, 'tint-turned.mp4'));
  const looks = [{}, { look: 'mono' }, { look: 'film' }, { saturation: 0.47, brightness: 0.325 }];
  const forBrowser = ['tint-601.mp4', 'tint-turned.mp4', 'tint-709.mp4'];
  const cases = [
    [{ draw: 'card' }, forBrowser, 360], [{ draw: 'ffmpeg' }, forBrowser, 360],
    // By height, since FFmpeg's own encoder names BT.601 below 720 lines, and BT.709 from there on.
    ...[360, 720].map((height) => [{ decode: 'ffmpeg', encode: 'ffmpeg' }, ['tint-601.mkv', 'tint-turned.mp4', 'tint-unnamed.mp4', 'tint-deep.mkv', 'tint-2020.mkv', 'tint-wide.mkv', 'tint-p3.mkv', 'tint-pal.mkv', 'tint-240.mkv', 'tint-rgb.mkv', 'tint-709.mkv'], height]),
  ];
  for (const [n, [prefer, names, height]] of cases.entries()) {
    const width = (height / 9) * 16;
    const parts = names.flatMap((_, i) => looks.map((look) => ({ file: i + 1, startUs: 0, endUs: 0.2 * S, ...look })));
    const times = parts.map((_, i) => (i * 0.2 + 0.1) * S);
    const { data, stills, played } = await runWithCard(async (prefer, names, edit, times, enough) => {
      const engine = new Engine({ prefer });
      const files = {};
      for (const [i, name] of names.entries()) files[i + 1] = await engine.open(await bytes(name));
      const reel = engine.join(files);
      const canvas = new OffscreenCanvas(1, 1).getContext('2d', { willReadFrequently: true });
      const middle = (picture, width, height) => {
        canvas.drawImage(picture, 0, 0, width, height, -width / 2, -height / 2, width, height);
        picture.close();
        return [...canvas.getImageData(0, 0, 1, 1).data.subarray(0, 3)];
      };
      const { file } = await reel.export(edit, enough);
      const stills = [];
      for (const us of times) {
        const bitmap = await reel.frame(us, { edit });
        stills.push(middle(bitmap, bitmap.width, bitmap.height));
      }
      const played = times.map(() => null);
      const play = (edit, take) => reel.play(edit, { onPicture: (picture, us, { width, height }) => take(us, () => middle(picture, width, height)) ?? picture.close() }).done;
      await play(edit, (us, look) => {
        const i = times.findIndex((t) => Math.abs(us - t) < 0.09e6);
        return i < 0 ? null : (played[i] = look());
      });
      // A slow machine leaves pictures out, and a part has only five: those parts once more, each by itself.
      for (let n = 0; n < 5; n++) {
        for (const [i, part] of edit.parts.entries()) if (played[i] === null) await play({ ...edit, parts: [part] }, (us, look) => (played[i] = look()));
      }
      const data = await base64(file);
      engine.close();
      return { data, stills, played };
    }, prefer, names, { canvas: { width, height, fps: 25 }, parts }, times, enough);
    const path = join(dir, `tint-${n}.mp4`);
    await writeFile(path, Buffer.from(data, 'base64'));
    const { stdout } = await ffmpeg('-i', path, '-vf', `crop=2:2:${width / 2}:${height / 2},scale=out_range=pc:flags=accurate_rnd+full_chroma_int,format=rgb24`, '-f', 'rawvideo', '-');
    const wrong = parts.flatMap((part, i) => {
      const name = names[part.file - 1];
      const all = { exported: [...stdout.subarray((i * 5 + 2) * 12, (i * 5 + 2) * 12 + 3)], still: stills[i], played: played[i] };
      if (i % looks.length === 0) all.file = own[name] ?? colour;
      const near = (a, b, most) => a !== null && b !== null && a.every((x, c) => Math.abs(x - b[c]) <= most);
      // The browser itself makes RGB of what plays where FFmpeg made it, less exactly.
      return near(all.exported, all.still, 3) && near(all.exported, all.played, 6) && near(all.exported, all.file ?? all.exported, 3) ? [] : [`${name} ${JSON.stringify(looks[i % looks.length])}: ${JSON.stringify(all)}`];
    });
    assert.deepEqual(wrong, [], `${JSON.stringify(prefer)}, ${height} lines`);
  }
});

test('who stops looking at single pictures gets back the memory for them, and the next one is the same', async () => {
  await browserFile();
  const r = await runWithCard(async () => {
    const S = 1e6;
    const engine = faulty({ draw: 'card' });
    const a = await engine.open(await bytes('h264.mp4'));
    const now = async () => (({ decoders, held, decoded }) => ({ decoders, held, decoded }))(await engine.counts('screen'));
    const rested = async () => {
      for (const until = performance.now() + 5000; ; await new Promise((resolve) => setTimeout(resolve, 50))) {
        const counts = await now();
        if (counts.decoders === 0 || performance.now() > until) return counts;
      }
    };
    const pixelsAt = async (media, us, edit = {}) => new Uint8Array(await pixels(await media.frame(us, { edit })).arrayBuffer());
    const same = (x, y) => x.length === y.length && x.every((v, i) => v === y[i]);
    const out = {};
    const first = await pixelsAt(a, 1.5 * S);
    out.looking = await now();
    out.rested = await rested();
    await pixelsAt(a, 1.5 * S, { look: 'mono' });
    out.recoloured = await now();
    out.isSame = same(first, await pixelsAt(a, 1.5 * S));
    const later = await pixelsAt(a, 1.7 * S);
    const fresh = faulty({ draw: 'card' });
    out.isLaterSame = same(later, await pixelsAt(await fresh.open(await bytes('h264.mp4')), 1.7 * S));
    fresh.close();
    // What plays has it at once, not only after a second.
    const began = performance.now();
    const playback = a.play({}, { onPicture: (picture) => picture.close() });
    out.playing = await now();
    out.playingAfterMs = performance.now() - began;
    playback.stop();
    // Once the file is among others, what showed it alone is closed: the same picture has to be decoded again.
    await pixelsAt(a, 1.5 * S);
    const b = await engine.open(await bytes('h264.mp4'));
    const reel = engine.join({ 1: a, 2: b });
    const edit = { canvas: { width: 640, height: 360, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: S }, { file: 2, startUs: S, endUs: 2 * S }] };
    for (const us of [0.5 * S, 1.5 * S]) (await reel.frame(us, { edit })).close();
    out.joined = await now();
    out.joinedRested = await rested();
    await pixelsAt(a, 1.5 * S);
    out.alone = await now();
    engine.close();
    return out;
  });
  const { looking, rested, recoloured, playing, joined, joinedRested, alone } = r;
  const what = JSON.stringify(r);
  assert.ok(looking.decoders === 1 && looking.held > 0, what);
  assert.deepEqual([rested.decoders, rested.held, recoloured.decoded], [0, 0, rested.decoded], what);
  assert.ok(r.isSame && r.isLaterSame, what);
  assert.ok(r.playingAfterMs < 900 && playing.decoders === 0 && playing.held === 0, what);
  assert.ok(joined.decoders > 0 && joinedRested.decoders === 0 && joinedRested.held === 0, what);
  assert.ok(alone.decoded > joinedRested.decoded, what);
});

test('closing one of the joined files ends only what is made of it', async () => {
  const names = await drawableFiles();
  const r = await page.run(async (names) => {
    const engine = new Engine();
    const open = async (name) => engine.open(await bytes(name));
    const [a, b, c] = await Promise.all(names.map(open));
    const reel = engine.join({ 1: a, 2: b, 3: c });
    const canvas = { width: 640, height: 360, fps: 30 };
    const of = (...files) => ({ canvas, parts: files.map((file) => ({ file, startUs: 0, endUs: 1e6 })) });
    // The state in which `edit` stops playing where `media` is closed half a second in, and up to where it came.
    const play = async (edit, media) => {
      let closing = null;
      let last = 0;
      const { done } = reel.play(edit, { onPicture: (picture, us) => {
        picture.close();
        last = us;
        if (us > 0.5e6) closing ??= media.close();
      } });
      return [await done, last > 1.8e6];
    };
    const strip = async (edit, media) => {
      let n = 0;
      try {
        await reel.thumbnails(Array.from({ length: 40 }, (_, i) => i * 4e4), ({ bitmap }) => {
          bitmap.close();
          if (++n === 3) media.close();
        }, { edit });
        return n;
      } catch (error) {
        return error.reason;
      }
    };
    const out = [await play(of(1, 3), b)];
    out.push(reel.lengthUs(of(1, 2)));
    const again = await open(names[1]);
    reel.add(2, again);
    out.push(await strip(of(1, 3), again));
    const last = await open(names[1]);
    reel.add(2, last);
    out.push(await strip(of(1, 2), last));
    out.push(await play(of(1, 3), c));
    engine.close();
    return out;
  }, names);
  assert.deepEqual(r, [['ended', true], 2 * S, 40, 'cancelled', ['stopped', false]]);
});

test('the graphics card changes the primaries of joined files as FFmpeg does', async () => {
  // 144 colours, since one alone may be some steps off: everything rounds to 8 bits, and a step of blue-yellow is two of
  // blue. The encoder of an export adds its own loss, up to 7 in one colour, so there only all of them together tell.
  const [across, down, side] = [16, 9, 40];
  const patches = Buffer.from(Array.from({ length: across * down * 3 }, (_, i) => 20 + ((i * 7919) % 216)));
  const row = (y) => Buffer.concat(Array.from({ length: across }, (_, x) => Buffer.alloc(side * 3, patches.subarray((y * across + x) * 3, (y * across + x) * 3 + 3))));
  await writeFile(join(dir, 'patches.rgb'), Buffer.concat(Array.from({ length: down * side }, (_, y) => row(Math.floor(y / side)))));
  const files = { plain: ['bt709', 'smpte170m', 'smpte170m'], wide: ['bt2020', 'bt2020', 'bt2020nc'], p3: ['smpte432', 'bt709', 'bt709'], pal: ['bt470bg', 'smpte170m', 'bt470bg'] };
  for (const [name, [primaries, matrix, says]] of Object.entries(files)) {
    await ffmpeg('-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', '640x360', '-r', '25', '-stream_loop', '24', '-i', join(dir, 'patches.rgb'), '-vf',
      `format=gbrp,scale=out_color_matrix=${matrix}:out_range=tv:flags=accurate_rnd+full_chroma_int,format=yuv420p,setparams=color_primaries=${primaries}:color_trc=bt709:colorspace=${says}`, '-c:v', 'ffv1', join(dir, `patches-${name}.mkv`));
    await exported(`patches-${name}.mkv`, `patches-${name}.mp4`, {}, { videoBitRate: 8e6 }); // which keeps its primaries
    const seen = await runWithCard(async (name, [across, down, side]) => {
      const canvas = new OffscreenCanvas(across * side, down * side).getContext('2d', { willReadFrequently: true });
      const seen = {};
      const grab = (picture) => {
        canvas.drawImage(picture, 0, 0);
        picture.close();
        const { data } = canvas.getImageData(0, 0, across * side, down * side);
        return Array.from({ length: across * down }, (_, i) => ((Math.floor(i / across) + 0.5) * side * across * side + ((i % across) + 0.5) * side) * 4).flatMap((at) => [...data.subarray(at, at + 3)]);
      };
      for (const look of ['none', 'film']) {
        const edit = { canvas: { width: across * side, height: down * side, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: 0.8e6, look }] };
        for (const draw of ['card', 'ffmpeg']) {
          const engine = new Engine({ prefer: { draw } });
          const reel = engine.join({ 1: await engine.open(await bytes(name)) });
          seen[`${look} ${draw}`] = grab(await reel.frame(0.4e6, { edit }));
          if (draw === 'card') seen[`${look} export`] = grab(await (await engine.open((await reel.export(edit, { videoBitRate: 8e6 })).file)).frame(0.4e6));
          engine.close();
        }
      }
      return seen;
    }, `patches-${name}.mp4`, [across, down, side]);
    for (const [a, b, most] of [['none card', 'none ffmpeg', 5], ['none export', 'none card', 12], ['film card', 'film ffmpeg', 5], ['film export', 'film card', 12]]) {
      const off = seen[a].map((v, i) => Math.abs(v - seen[b][i]));
      const mean = off.reduce((sum, v) => sum + v, 0) / off.length;
      assert.ok(mean < 1 && Math.max(...off) <= most, `${name}, ${a} and ${b}: ${mean.toFixed(2)} off, at most ${Math.max(...off)}`);
    }
  }
});

test('joined files go by the primaries that the file names, also where the stream in it names others', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'color=c=0xc83c28:s=1280x720:r=25:d=1', '-c:v', 'ffv1', '-pix_fmt', 'gbrp', join(dir, 'named.mkv'));
  await exported('named.mkv', 'named.mp4', {});
  const seen = {};
  for (const [name, stream, file] of [['stream-p3', 12, 1], ['file-p3', 1, 12]]) {
    await ffmpeg('-i', join(dir, 'named.mp4'), '-c', 'copy', '-bsf:v', `h264_metadata=colour_primaries=${stream}:transfer_characteristics=1:matrix_coefficients=1`, join(dir, `${name}.mp4`));
    const data = await readFile(join(dir, `${name}.mp4`));
    const at = data.indexOf('colrnclx') + 8;
    assert.ok(at > 8, 'the file names its colours');
    data.writeUInt16BE(file, at);
    await writeFile(join(dir, `${name}.mp4`), data);
    for (const by of ['browser', 'ffmpeg']) {
      const edit = { canvas: { width: 1280, height: 720, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: 0.4 * S }] };
      const r = await exportedReel([`${name}.mp4`], `${name}-${by}.mp4`, edit, { by, copy: 'never', times: [0.2 * S] });
      assert.equal(r.decodedBy, by);
      const { stdout } = await ffmpeg('-i', r.path, '-frames:v', '1', '-vf', 'crop=2:2:640:360,scale=out_range=pc:flags=accurate_rnd+full_chroma_int,format=rgb24', '-f', 'rawvideo', '-');
      const middle = (360 * 1280 + 640) * 4;
      seen[`${name}, export by ${by}`] = [...stdout.subarray(0, 3)];
      seen[`${name}, still by ${by}`] = [...r.shown[0].subarray(middle, middle + 3)];
    }
  }
  // The red of P3 is a stronger one than that of BT.709: worked out from both primaries, with light as sRGB has it.
  const wanted = { 'stream-p3': [200, 60, 40], 'file-p3': [217, 42, 23] };
  for (const [what, rgb] of Object.entries(seen)) assert.ok(rgb.every((v, i) => Math.abs(v - wanted[what.split(',')[0]][i]) <= 5), JSON.stringify(seen));
});

test('strong colours side by side stay apart when the primaries change', async () => {
  // Three rows of fields, in each of which only V, U or the light goes on from one to the next.
  const at = 'floor(X/16)';
  await ffmpeg('-f', 'lavfi', '-i', 'nullsrc=s=224x48:r=25:d=0.2', '-vf',
    `format=yuv420p,geq=lum='if(eq(floor(Y/16),2),70+9*${at},90)':cb='if(eq(floor(Y/8),1),130+5*floor(X/8),110)':cr='if(eq(floor(Y/8),0),130+5*floor(X/8),if(eq(floor(Y/8),1),110,150))',setparams=color_primaries=smpte432:color_trc=bt709:colorspace=bt709:range=tv`,
    '-c:v', 'ffv1', join(dir, 'fields.mkv'));
  const rows = await page.run(async () => {
    const engine = new Engine({ prefer: { decode: 'ffmpeg' } });
    const picture = await (await engine.open(await bytes('fields.mkv'))).frame(0, { edit: { canvas: { width: 224, height: 48, fps: 25 } } });
    const canvas = new OffscreenCanvas(224, 48).getContext('2d');
    canvas.drawImage(picture, 0, 0);
    engine.close();
    return [8, 24, 40].map((y) => Array.from({ length: 14 }, (_, i) => canvas.getImageData(16 * i + 8, y, 1, 1).data.subarray(0, 3).join()));
  });
  for (const [i, row] of rows.entries()) assert.equal(new Set(row).size, 14, `row ${i}: ${row.join(' ')}`);
});

test('of more pictures than the result has room for, an export takes the ones that are on screen', async () => {
  // Each one lighter than the last, so that every picture tells which one it is.
  await ffmpeg('-f', 'lavfi', '-i', 'color=black:s=320x180:r=60:d=1.5', '-vf', "geq=lum='30+2*N':cb=128:cr=128,format=yuv420p", '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'steps-mpeg4.mp4'));
  await exported('steps-mpeg4.mp4', 'steps.mp4', {});
  const parts = [{ file: 1, startUs: 0.1 * S, endUs: 0.7 * S }, { file: 1, startUs: 0.2 * S, endUs: 1.4 * S, speed: 2 }, { file: 1, startUs: 1 * S, endUs: 1.25 * S, speed: 0.5 }];
  for (const fps of [30, 25, 60]) {
    const canvas = { width: 320, height: 180, fps };
    const lights = {};
    for (const by of ['browser', 'ffmpeg']) {
      const r = await exportedReel(['steps.mp4'], `steps-${fps}-${by}.mp4`, { canvas, parts }, { by });
      assert.equal(r.decodedBy, by);
      const { stdout } = await ffmpeg('-i', r.path, '-vf', 'scale=1:1:flags=area,format=gray', '-f', 'rawvideo', '-');
      lights[by] = [...stdout];
    }
    assert.equal(lights.browser.length, Math.round(1.7 * fps));
    const off = Math.max(...lights.browser.map((light, i) => Math.abs(light - lights.ffmpeg[i])));
    assert.ok(off <= 1, `at ${fps}: ${off} off\n${lights.browser}\n${lights.ffmpeg}`);
  }
});

test('joined files can be added to, give small pictures, and say which one an error is about', async () => {
  const names = await drawableFiles();
  await ffmpeg('-f', 'lavfi', '-i', 'sine=d=1', join(dir, 'only-sound.wav'));
  const r = await page.run(async (names) => {
    const why = async (work) => {
      try {
        return `no error: ${await work()}`;
      } catch (error) {
        return [error.reason, error.file ?? null];
      }
    };
    const engine = new Engine();
    const [a, b, c, sound] = await Promise.all([...names, 'only-sound.wav'].map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join({ 1: a, 4: b });
    const out = {};
    out.refused = [
      await why(() => engine.join({})), await why(() => reel.add(4, c)), await why(() => reel.add(5, sound)), await why(() => reel.add(5, {})), await why(() => reel.add(5, reel)),
      await why(() => reel.lengthUs({ parts: [{ file: 9, startUs: 0, endUs: 1e6 }] })), await why(() => reel.peaks(10)), await why(() => reel.loudness()), await why(() => reel.samples()),
    ];
    reel.add(9, c);
    // Without a canvas it is that of the first part.
    out.size = [await reel.plan({ parts: [{ file: 4, startUs: 0, endUs: 1e6 }, { file: 9, startUs: 0, endUs: 1e6 }] }), await reel.plan({})].map(({ width, height, fpsNum, fpsDen, lengthUs }) => [width, height, fpsNum / fpsDen, lengthUs]);
    const small = [];
    await reel.thumbnails([0.2e6, 1.1e6, 2.1e6], ({ index, bitmap }) => small.push([index, bitmap.width, bitmap.height]), {
      edit: { canvas: { width: 640, height: 360, fps: 30 }, parts: [1, 4, 9].map((file) => ({ file, startUs: 0, endUs: 1e6 })) }, maxWidth: 160, maxHeight: 90,
    });
    out.small = small;
    const edit = { parts: [{ file: 1, startUs: 0, endUs: 1e6 }, { file: 4, startUs: 0, endUs: 1e6 }] };
    await b.close();
    out.closed = [await why(() => reel.frame(0, { edit })), await why(() => reel.export(edit)), await why(() => reel.play(edit))];
    // The others go on, and the number is free for another one.
    const alone = { canvas: { width: 640, height: 360, fps: 30 }, parts: [{ file: 1, startUs: 0, endUs: 1e6 }] };
    out.alone = [(await reel.frame(0, { edit: alone })).width, await reel.play(alone).done, await why(() => reel.plan({}))];
    reel.add(4, await engine.open(await bytes(names[1])));
    out.again = (await reel.frame(1.5e6, { edit: { ...alone, parts: [...alone.parts, { file: 4, startUs: 0, endUs: 1e6 }] } })).width;
    const strip = why(() => reel.thumbnails(Array.from({ length: 40 }, (_, i) => i * 2e4), ({ bitmap }) => bitmap.close(), { edit: alone }));
    await reel.close();
    out.strip = await strip;
    out.over = await why(() => reel.frame(0, { edit }));
    out.others = (await a.frame(0)).width; // the files are still open
    engine.close();
    return out;
  }, names);
  assert.deepEqual(r.refused, [['bad-edit', null], ['bad-edit', 4], ['no-picture', 5], ['bad-edit', 5], ['bad-edit', 5], ['bad-edit', null], ['failed', null], ['failed', null], ['failed', null]]);
  assert.deepEqual(r.size, [[360, 640, 60, 2 * S], [640, 360, 25, r.size[1][3]]]);
  assert.deepEqual(r.small, [[0, 160, 90], [1, 160, 90], [2, 160, 90]]);
  assert.deepEqual(r.closed, Array(3).fill(['closed', 4]));
  assert.deepEqual([r.alone, r.again, r.strip], [[640, 'ended', ['closed', 4]], 640, ['cancelled', null]]);
  assert.deepEqual([r.over, r.others], [['closed', null], 640]);
});

test('loudness() matches FFmpeg ebur128 within 0.5 LUFS, normalizes exports to -16 LUFS, and matches play() limiter at volume 10', async () => {
  await browserFile();
  const cases = [
    ['lufs-speech.m4a', 'ebur128=framelog=quiet:dualmono=true', ['-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=48000:a=0.4,bandpass=f=800:w=1200:width_type=h,tremolo=f=3.5:d=0.9', '-ac', '1', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-music.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'sine=f=110:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=3500:d=3:r=48000', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=white:r=48000:a=0.05', '-filter_complex', '[0:a]volume=0.25[a];[1:a]volume=0.12[b];[a][b][2:a]amix=inputs=3:normalize=0,pan=stereo|c0=c0|c1=0.8*c0[out]', '-map', '[out]', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-bright44.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'anoisesrc=d=3:c=white:r=44100:a=0.12:s=1', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=white:r=44100:a=0.12:s=2', '-filter_complex', '[0:a][1:a]amerge=inputs=2,highpass=f=3000[out]', '-map', '[out]', '-ar', '44100', '-c:a', 'aac']],
    ['lufs-live.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'anoisesrc=d=4:c=pink:r=48000:a=0.3:s=7', '-f', 'lavfi', '-i', 'anoisesrc=d=4:c=pink:r=48000:a=0.3:s=9', '-filter_complex', '[0:a][1:a]amerge=inputs=2,volume=volume=\'if(lt(mod(t,2),0.6),0.05,0.8)\':eval=frame[out]', '-map', '[out]', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-51.m4a', 'aformat=sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo,ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'sine=f=440:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=880:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=60:d=3:r=48000', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=48000:a=0.2:s=3', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=48000:a=0.2:s=4', '-filter_complex', '[0:a]volume=0.15[fl];[1:a]volume=0.15[fr];[0:a]volume=0.1[fc];[2:a]volume=0.8[lfe];[3:a]volume=0.25[bl];[4:a]volume=0.25[br];[fl][fr][fc][lfe][bl][br]join=inputs=6:channel_layout=5.1[out]', '-map', '[out]', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-22k.m4a', 'ebur128=framelog=quiet:dualmono=true', ['-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=22050:a=0.2', '-ac', '1', '-ar', '22050', '-c:a', 'aac']],
    ['lufs-lead-sil.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=stereo:d=3', '-f', 'lavfi', '-i', 'sine=f=1000:d=2:r=48000', '-filter_complex', '[1:a]volume=0.2,pan=stereo|c0=c0|c1=c0[s];[0:a][s]concat=n=2:v=0:a=1[out]', '-map', '[out]', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-quiet.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=48000:a=0.015', '-ac', '2', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-bass.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'sine=f=60:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=200:d=3:r=48000', '-filter_complex', '[0:a]volume=0.5[a];[1:a]volume=0.2[b];[a][b]amix=inputs=2:normalize=0,pan=stereo|c0=c0|c1=c0[out]', '-map', '[out]', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-pan-l.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'sine=f=1000:d=3:r=48000', '-filter_complex', '[0:a]volume=0.25,pan=stereo|c0=c0|c1=0*c0[out]', '-map', '[out]', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-short.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'sine=f=1000:d=0.3:r=48000', '-ac', '2', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-silent.m4a', 'ebur128=framelog=quiet', ['-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=stereo:d=2', '-ar', '48000', '-c:a', 'aac']],
  ];
  const measureEbur = async (file, af = 'ebur128=framelog=quiet') => {
    const { stderr } = await run('ffmpeg', ['-i', file, '-af', af, '-f', 'null', '-'], { encoding: 'utf8', maxBuffer: 1 << 24 });
    const m = stderr.match(/I:\s+(-?\d+\.\d+)\s+LUFS/);
    const v = m ? parseFloat(m[1]) : null;
    return v !== null && v <= -70 ? null : v;
  };
  const refs = {};
  for (const [name, af, args] of cases) {
    const file = join(dir, name);
    await ffmpeg(...args, file);
    refs[name] = await measureEbur(file, af);
  }

  // End-to-end normalization inputs: H.264 video + audio at levels that land at -16 LUFS without hitting the -3 dB limiter.
  const e2eClips = [
    ['lufs-e2e-mono.mp4', ['-i', join(dir, 'h264.mp4'), '-t', '3', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=48000:a=0.22,highpass=f=200,lowpass=f=3000', '-map', '0:v', '-map', '1:a', '-c:v', 'copy', '-ac', '1', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-e2e-stereo.mp4', ['-i', join(dir, 'h264.mp4'), '-t', '3', '-f', 'lavfi', '-i', 'sine=f=110:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=3500:d=3:r=48000', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=48000:a=0.10', '-filter_complex', '[1:a]volume=0.15[a];[2:a]volume=0.08[b];[a][b][3:a]amix=inputs=3:normalize=0,pan=stereo|c0=c0|c1=0.8*c0[out]', '-map', '0:v', '-map', '[out]', '-c:v', 'copy', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-e2e-51.mp4', ['-i', join(dir, 'h264.mp4'), '-t', '3', '-f', 'lavfi', '-i', 'sine=f=440:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=880:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=60:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=330:d=3:r=48000', '-f', 'lavfi', '-i', 'sine=f=550:d=3:r=48000', '-filter_complex', '[1:a]volume=0.12[fl];[2:a]volume=0.12[fr];[1:a]volume=0.10[fc];[3:a]volume=0.5[lfe];[4:a]volume=0.30[bl];[5:a]volume=0.30[br];[fl][fr][fc][lfe][bl][br]join=inputs=6:channel_layout=5.1[out]', '-map', '0:v', '-map', '[out]', '-c:v', 'copy', '-ar', '48000', '-c:a', 'aac']],
    ['lufs-e2e-44k.mp4', ['-i', join(dir, 'h264.mp4'), '-t', '3', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=44100:a=0.22:s=1', '-f', 'lavfi', '-i', 'anoisesrc=d=3:c=pink:r=44100:a=0.22:s=2', '-filter_complex', '[1:a][2:a]amerge=inputs=2[out]', '-map', '0:v', '-map', '[out]', '-c:v', 'copy', '-ar', '44100', '-c:a', 'aac']],
  ];
  for (const [name, args] of e2eClips) await ffmpeg(...args, join(dir, name));

  const names = cases.map(([name]) => name);
  const e2eNames = e2eClips.map(([name]) => name);
  const res = await page.run(async (names, e2eNames) => {
    const engine = new Engine();
    const got = {};
    for (const name of names) {
      const m = await engine.open(await bytes(name));
      got[name] = await m.loudness();
      await m.close();
    }
    // Video without audio returns null (never throws no-sound).
    const mute = await engine.open(await bytes('silent.mp4'));
    const muteLufs = await mute.loudness();
    await mute.close();

    // peaks() returns Float32Array unchanged (including count 0) and populates loudness() cache; concurrent calls reuse one pass.
    const m1 = await engine.open(await bytes('lufs-music.m4a'));
    const p0 = await m1.peaks(0);
    const p1 = await m1.peaks(16);
    const t0 = performance.now();
    const lAfterPeaks = await m1.loudness();
    const cachedMs = performance.now() - t0;
    await m1.close();
    const closedReason = await why(() => m1.loudness());

    const m2 = await engine.open(await bytes('lufs-music.m4a'));
    const [p2, lConcurrent] = await Promise.all([m2.peaks(16), m2.loudness()]);
    await m2.close();

    const m3 = await engine.open(await bytes('lufs-music.m4a'));
    const [lDualA, lDualB] = await Promise.all([m3.loudness(), m3.loudness()]);
    await m3.close();

    // End-to-end normalization to -16 LUFS on both copy:'auto' (audio-only re-encode) and copy:'never' (full transcode).
    const e2e = [];
    for (const name of e2eNames) {
      const m = await engine.open(await bytes(name));
      const lufs = await m.loudness();
      const volume = 10 ** ((-16 - lufs) / 20);
      for (const copy of ['auto', 'never']) {
        const exp = await m.export({ volume }, { copy });
        const bytesOut = [...new Uint8Array(await exp.file.arrayBuffer())];
        exp.release();
        e2e.push({ name, copy, lufs, volume, copied: exp.copied, sound: exp.sound, bytesOut });
      }
      await m.close();
    }

    // volume: 12 stays on copy-video + encode-audio path with limiter.
    const v = await engine.open(await bytes('h264.mp4'));
    const plan = await v.plan({ volume: 12 });
    const exp = await v.export({ volume: 12 }, { copy: 'auto' });
    const saved = new Uint8Array(await exp.file.arrayBuffer());
    exp.release();
    await v.close();
    engine.close();
    return {
      got, muteLufs, isF32: p0 instanceof Float32Array && p0.length === 0 && p1 instanceof Float32Array && p2 instanceof Float32Array, len: p1.length,
      lAfterPeaks, lConcurrent, lDualA, lDualB, cachedMs, closedReason, e2e,
      planCopy: plan.copy, expCopied: exp.copied, expSound: exp.sound, expFellBack: exp.fellBack, expBecause: exp.because, saved: [...saved],
    };
  }, names, e2eNames);

  for (const name of names) {
    const want = refs[name];
    const actual = res.got[name];
    if (want === null) {
      assert.equal(actual, null, `${name}: expected null, got ${actual}`);
    } else {
      assert.ok(typeof actual === 'number' && Math.abs(actual - want) <= 0.5, `${name}: got ${actual}, ebur128 ${want}, diff ${(actual - want).toFixed(2)}`);
    }
  }
  assert.equal(res.muteLufs, null);
  assert.equal(res.isF32, true);
  assert.equal(res.len, 16);
  assert.equal(res.lAfterPeaks, res.got['lufs-music.m4a']);
  assert.equal(res.lConcurrent, res.got['lufs-music.m4a']);
  assert.equal(res.lDualA, res.got['lufs-music.m4a']);
  assert.equal(res.lDualB, res.got['lufs-music.m4a']);
  assert.ok(res.cachedMs < 20, `cached loudness() should be instant, took ${res.cachedMs} ms`);
  assert.equal(res.closedReason, 'closed');

  for (const row of res.e2e) {
    assert.equal(row.copied, row.copy === 'auto', `${row.name} (${row.copy}): copied=${row.copied}`);
    assert.equal(row.sound, 'encode', `${row.name} (${row.copy}): sound=${row.sound}`);
    const outPath = join(dir, `e2e-${row.copy}-${row.name}`);
    await writeFile(outPath, Uint8Array.from(row.bytesOut));
    const outLufs = await measureEbur(outPath);
    assert.ok(outLufs !== null && Math.abs(outLufs - -16) <= 1.0, `${row.name} (${row.copy}): measured=${row.lufs.toFixed(2)} vol=${row.volume.toFixed(3)} -> export=${outLufs}`);
  }

  assert.equal(res.planCopy.possible, true);
  assert.equal(res.planCopy.sound, 'encode');
  assert.equal(res.expCopied, true, `expCopied=false because=${res.expBecause} fellBack=${res.expFellBack}`);
  assert.equal(res.expSound, 'encode');
  const outMp4 = join(dir, 'vol12-copy.mp4');
  await writeFile(outMp4, Uint8Array.from(res.saved));
  const { stderr: peakOut } = await run('ffmpeg', ['-i', outMp4, '-af', 'volumedetect', '-f', 'null', '-'], { encoding: 'utf8', maxBuffer: 1 << 24 });
  const maxDb = parseFloat(peakOut.match(/max_volume:\s*(-?\d+\.\d+)\s*dB/)?.[1] ?? '0');
  assert.ok(maxDb > -6 && maxDb <= 0.1, `volume=12 copy export peak should be boosted and limited: ${maxDb} dB`);

  // Preview play() at volume: 10 applies the same -3 dB limiter as export (within 0.5 dB RMS).
  const vol10Edit = { parts: [{ startUs: 0, endUs: 2 * S }], volume: 10 };
  const [playVol10, expVol10] = [
    await played('mpeg4.mp4', vol10Edit),
    await exported('mpeg4.mp4', 'vol10-play-match.mp4', vol10Edit),
  ];
  const [playSides, expSides] = [await sidesOf(playVol10), await sidesOf(expVol10)];
  const rmsDb = (w) => {
    const slice = w.subarray(Math.round(0.3 * 48000), Math.round(1.7 * 48000));
    let s = 0;
    for (let i = 0; i < slice.length; i++) s += slice[i] * slice[i];
    return 10 * Math.log10(s / slice.length);
  };
  for (let ch = 0; ch < 2; ch++) {
    const pPeak = playSides[ch].reduce((m, x) => Math.max(m, Math.abs(x)), 0);
    assert.ok(pPeak > 0.65 && pPeak < 0.708, `play volume=10 ch${ch} peak should be limited near -3 dBFS: ${pPeak}`);
    const diffDb = Math.abs(rmsDb(playSides[ch]) - rmsDb(expSides[ch]));
    assert.ok(diffDb <= 0.5, `play vs export volume=10 ch${ch} diff ${diffDb.toFixed(2)} dB > 0.5 dB`);
  }
});

test('music with duck: true lowers during speech, matches preview and export from 20 random starts, and handles mute, silence, transitions, and speed', async () => {
  await browserFile();
  // 10 s speech-like clip: 1440 Hz tone bursts with 200 ms inter-word gaps and a 1.5 s silent middle section.
  // Music is a steady 240 Hz tone (orthogonal to 1440 Hz over 50 ms = 2400-sample windows at 48 kHz).
  const speechExpr = "0.28*sin(2*PI*1440*t)*(" +
    "between(t,1.2,1.9)+between(t,2.1,2.8)+between(t,3.0,3.7)+between(t,3.9,4.5)+" +
    "between(t,6.0,6.8)+between(t,7.0,7.8)+between(t,8.0,8.6))";
  await Promise.all([
    ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=10',
      '-f', 'lavfi', '-i', `aevalsrc='${speechExpr}':s=48000:d=10`,
      '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'aac', '-b:a', '128k', '-ac', '2', '-ar', '48000',
      join(dir, 'duck-speech.mp4'),
    ),
    ffmpeg(
      '-f', 'lavfi', '-i', 'aevalsrc=0.22*sin(2*PI*240*t):s=48000:d=12',
      '-c:a', 'pcm_s16le', '-ac', '2', '-ar', '48000',
      join(dir, 'duck-bgm.wav'),
    ),
  ]);

  const SR = 48_000;
  const decodeLeft = async (mp4Path) => {
    const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', mp4Path, '-vn', '-ar', String(SR), '-af', 'pan=mono|c0=c0', '-f', 'f32le', 'pipe:1'], {
      encoding: 'buffer', maxBuffer: 1 << 26,
    });
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  // Exact Goertzel / DFT magnitude in dBFS at 240 Hz over a 50 ms (2400-sample, 12-cycle) window.
  const musicDbAt = (pcm, sampleStart, winSamples = 2400) => {
    let re = 0;
    let im = 0;
    const w = (2 * Math.PI * 240) / SR;
    for (let i = 0; i < winSamples; i++) {
      const s = pcm[sampleStart + i] ?? 0;
      const ph = w * i;
      re += s * Math.cos(ph);
      im += s * Math.sin(ph);
    }
    const rms = Math.hypot(re, im) * (Math.SQRT2 / winSamples);
    return 20 * Math.log10(rms + 1e-9);
  };

  // 1. Export with duck omitted vs duck: false must be sample-for-sample identical, and duck: true lowers during speech.
  const expOmit = await exported('duck-speech.mp4', 'duck-omit.mp4', {}, { sounds: [{ name: 'duck-bgm.wav' }] });
  const expFalse = await exported('duck-speech.mp4', 'duck-false.mp4', {}, { sounds: [{ name: 'duck-bgm.wav', duck: false }] });
  const expDuck = await exported('duck-speech.mp4', 'duck-true.mp4', {}, { sounds: [{ name: 'duck-bgm.wav', duck: true }] });
  const expMute = await exported('silent.mp4', 'duck-mute.mp4', {}, { sounds: [{ name: 'duck-bgm.wav', duck: true }] });
  const [pcmOmit, pcmFalse, pcmDuck, pcmMute] = await Promise.all([
    decodeLeft(expOmit.path), decodeLeft(expFalse.path), decodeLeft(expDuck.path), decodeLeft(expMute.path),
  ]);
  assert.equal(Buffer.compare(Buffer.from(pcmOmit.buffer, pcmOmit.byteOffset, pcmOmit.byteLength), Buffer.from(pcmFalse.buffer, pcmFalse.byteOffset, pcmFalse.byteLength)), 0, 'duck: false must match omitted sample-for-sample');

  const fullMusicDb = musicDbAt(pcmFalse, Math.round(2.5 * SR));
  // Intro silence (0.3s), silent middle section (5.4s), outro silence (9.5s, after 8.6 + 0.77s hold+release): music full level.
  for (const t of [0.3, 5.4, 9.5]) {
    const d = Math.abs(musicDbAt(pcmDuck, Math.round(t * SR)) - fullMusicDb);
    assert.ok(d <= 0.5, `silent section at ${t}s should stay full level: diff ${d.toFixed(2)} dB`);
  }
  // During speech and across 200 ms inter-word gaps (2.0s, 2.9s, 3.8s, 6.9s, 7.9s): music stays ducked ~12 dB without pumping!
  for (const t of [1.5, 2.0, 2.4, 2.9, 3.3, 3.8, 4.2, 6.4, 6.9, 7.4, 7.9, 8.3]) {
    const drop = musicDbAt(pcmDuck, Math.round(t * SR)) - fullMusicDb;
    assert.ok(drop <= -11.0 && drop >= -13.0, `speech/gap at ${t}s should stay ducked ~-12 dB without pumping: ${drop.toFixed(2)} dB`);
  }
  // No-sound video: music with duck: true stays at full volume.
  assert.ok(Math.abs(musicDbAt(pcmMute, Math.round(0.5 * SR)) - fullMusicDb) <= 0.5, 'no-sound video must not duck music');

  // 2. 20 random start times: preview (play) vs export music level diff <= 0.5 dB, and mid-speech starts never pop loud.
  const startsUs = [
    120_000, 680_000, 1_080_000, 1_240_000, 1_560_000,
    2_040_000, 2_480_000, 2_920_000, 3_400_000, 3_880_000,
    4_240_000, 4_600_000, 4_880_000, 5_160_000, 5_560_000,
    6_160_000, 6_840_000, 7_440_000, 8_240_000, 9_120_000,
  ];
  assert.equal(startsUs.length, 20);
  const capturePreview = (videoName, edit, soundOpts, starts) => page.run(async (videoName, edit, soundOpts, starts) => {
    const eng = new Engine();
    const media = await eng.open(await bytes(videoName));
    const bgm = await eng.open(await bytes('duck-bgm.wav'));
    const sounds = [{ media: bgm, ...soundOpts }];
    const out = [];
    const { start } = AudioBufferSourceNode.prototype;
    try {
      for (const fromUs of starts) {
        const chunks = [];
        let gotSamples = 0;
        let pb = null;
        AudioBufferSourceNode.prototype.start = function (when, offset) {
          const ch0 = this.buffer.getChannelData(0).slice();
          chunks.push(ch0);
          gotSamples += ch0.length;
          const ret = start.call(this, when, offset);
          if (gotSamples >= 14400) queueMicrotask(() => pb?.stop());
          return ret;
        };
        pb = media.play(edit, { fromUs, sounds, onPicture: (p) => p.close() });
        await pb.done;
        const total = Math.min(gotSamples, 14400);
        const pcm = new Float32Array(total);
        let at = 0;
        for (const c of chunks) {
          const n = Math.min(c.length, total - at);
          pcm.set(c.subarray(0, n), at);
          at += n;
        }
        out.push({ fromUs, pcm: await base64(new Blob([pcm])) });
      }
    } finally {
      AudioBufferSourceNode.prototype.start = start;
      await bgm.close();
      await media.close();
      eng.close();
    }
    return out;
  }, videoName, edit, soundOpts, starts);

  const previews = await capturePreview('duck-speech.mp4', {}, { duck: true }, startsUs);
  for (const { fromUs, pcm: b64 } of previews) {
    const buf = Buffer.from(b64, 'base64');
    const prevPcm = new Float32Array(buf.buffer, buf.byteOffset, buf.byteLength / 4);
    const expSample = Math.round((fromUs * SR) / S);
    // Compare 5 windows of 50 ms each (250 ms from start, skipping tiny AAC encoder priming drift <= 22 ms).
    for (let w = 0; w < 5; w++) {
      const wOff = w * 2400;
      const prevDb = musicDbAt(prevPcm, wOff);
      const expDb = musicDbAt(pcmDuck, expSample + wOff);
      const diff = Math.abs(prevDb - expDb);
      assert.ok(diff <= 0.5, `start=${fromUs / S}s win=${w}: preview ${prevDb.toFixed(2)} vs export ${expDb.toFixed(2)} (diff ${diff.toFixed(2)} dB)`);
    }
    // Mid-speech starts must already be ducked in the very first 50 ms window (never pop loud first).
    if ([1_560_000, 2_480_000, 3_400_000, 6_840_000, 7_440_000].includes(fromUs)) {
      const firstDrop = musicDbAt(prevPcm, 0) - fullMusicDb;
      assert.ok(firstDrop <= -11.0, `mid-speech start=${fromUs / S}s popped loud first: ${firstDrop.toFixed(2)} dB`);
    }
  }

  // 3. Transitions (dissolve) and speed changes (2x and 0.5x): export and mid-clip preview match within 0.5 dB.
  const transEdit = {
    parts: [
      { startUs: 0, endUs: 4 * S },
      { startUs: 5 * S, endUs: 9 * S, enter: { kind: 'dissolve', lengthUs: 600_000 } },
    ],
  };
  const expTrans = await exported('duck-speech.mp4', 'duck-trans.mp4', transEdit, { sounds: [{ name: 'duck-bgm.wav', duck: true }] });
  const pcmTrans = await decodeLeft(expTrans.path);
  const prevTrans = await capturePreview('duck-speech.mp4', transEdit, { duck: true }, [3_800_000, 4_200_000, 5_600_000]);
  for (const { fromUs, pcm: b64 } of prevTrans) {
    const buf = Buffer.from(b64, 'base64');
    const prevPcm = new Float32Array(buf.buffer, buf.byteOffset, buf.byteLength / 4);
    const expSample = Math.round((fromUs * SR) / S);
    const diff = Math.abs(musicDbAt(prevPcm, 2400) - musicDbAt(pcmTrans, expSample + 2400));
    assert.ok(diff <= 0.5, `transition start=${fromUs / S}s: diff ${diff.toFixed(2)} dB`);
  }

  const speedEdit = {
    parts: [
      { startUs: 0, endUs: 5 * S, speed: 2 }, // 2.5 s output: speech at 0.6..2.25 s
      { startUs: 5 * S, endUs: 8 * S, speed: 0.5 }, // 6.0 s output: silence 2.5..4.5 s, speech 4.5..8.5 s
    ],
  };
  const expSpeed = await exported('duck-speech.mp4', 'duck-speed.mp4', speedEdit, { sounds: [{ name: 'duck-bgm.wav', duck: true }] });
  const pcmSpeed = await decodeLeft(expSpeed.path);
  const prevSpeed = await capturePreview('duck-speech.mp4', speedEdit, { duck: true }, [1_200_000, 3_400_000, 5_600_000]);
  for (const { fromUs, pcm: b64 } of prevSpeed) {
    const buf = Buffer.from(b64, 'base64');
    const prevPcm = new Float32Array(buf.buffer, buf.byteOffset, buf.byteLength / 4);
    const expSample = Math.round((fromUs * SR) / S);
    const diff = Math.abs(musicDbAt(prevPcm, 2400) - musicDbAt(pcmSpeed, expSample + 2400));
    assert.ok(diff <= 0.5, `speed start=${fromUs / S}s: diff ${diff.toFixed(2)} dB`);
  }
  assert.ok(musicDbAt(pcmSpeed, Math.round(1.4 * SR)) - fullMusicDb <= -11.0, '2x speech part should duck music');
  assert.ok(Math.abs(musicDbAt(pcmSpeed, Math.round(3.6 * SR)) - fullMusicDb) <= 0.5, '0.5x silent stretch should release music');
  assert.ok(musicDbAt(pcmSpeed, Math.round(6.0 * SR)) - fullMusicDb <= -11.0, '0.5x speech stretch should duck music');

  // 4. Damaged audio packet or truncated tail in the 1 s warmup window must never fail playback starting 0.5 s later.
  const hurtSpeech = await readFile(join(dir, 'duck-speech.mp4'));
  const { stdout: pktJson } = await run('ffprobe', ['-v', 'error', '-select_streams', 'a:0', '-show_entries', 'packet=pos,size,pts_time', '-of', 'json', join(dir, 'duck-speech.mp4')], { maxBuffer: 1 << 26 });
  const aPkts = JSON.parse(pktJson).packets.map(({ pos, size, pts_time: pts }) => ({ pos: Number(pos), size: Number(size), pts: Number(pts) }));
  const badPkts = aPkts.filter(({ pts }) => pts >= 1.9 && pts <= 2.1);
  assert.ok(badPkts.length > 0, 'expected audio packets near 2.0 s');
  for (const { pos, size } of badPkts) hurtSpeech.fill(0xff, pos, pos + size);
  await writeFile(join(dir, 'duck-hurt.mp4'), hurtSpeech);
  const prevHurt = await capturePreview('duck-hurt.mp4', {}, { duck: true }, [2_500_000]);
  assert.equal(prevHurt.length, 1);
  const hurtBuf = Buffer.from(prevHurt[0].pcm, 'base64');
  assert.ok(hurtBuf.byteLength >= 4800 * 4, 'playback 0.5 s after damaged audio must still produce sound');

  // Truncated MKV tail: start 0.5 s after a mid-file point while tail is missing — warmup must not error out.
  await ffmpeg('-i', join(dir, 'duck-speech.mp4'), '-c', 'copy', join(dir, 'duck-speech.mkv'));
  const truncMkv = await cutTo('duck-speech.mkv', 0.45);
  const prevTrunc = await capturePreview(truncMkv, {}, { duck: true }, [2_500_000]);
  assert.equal(prevTrunc.length, 1);
  assert.ok(Buffer.from(prevTrunc[0].pcm, 'base64').byteLength >= 4800 * 4, 'playback on truncated file must still produce sound');

  // 5. Joined reel (one silent file, one 44.1 kHz mono file, one stereo speech file): mid-clip play matches export.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=3',
    '-f', 'lavfi', '-i', `aevalsrc='0.28*sin(2*PI*1440*t)*between(t,0.4,2.4)':s=44100:d=3`,
    '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'aac', '-b:a', '96k', '-ac', '1', '-ar', '44100',
    join(dir, 'duck-mono44.mp4'),
  );
  const joinEdit = {
    canvas: { width: 320, height: 180, fps: 25 },
    parts: [
      { file: 1, startUs: 0, endUs: 2 * S },
      { file: 2, startUs: 0, endUs: 2 * S },
      { file: 3, startUs: 0, endUs: 3 * S },
    ],
  };
  const joinRes = await page.run(async (joinEdit, starts) => {
    const eng = new Engine();
    const [a, b, c, bgm] = await Promise.all(['duck-speech.mp4', 'silent.mp4', 'duck-mono44.mp4', 'duck-bgm.wav'].map(async (n) => eng.open(await bytes(n))));
    const reel = eng.join({ 1: a, 2: b, 3: c });
    const sounds = [{ media: bgm, duck: true }];
    const exp = await reel.export(joinEdit, { sounds, copy: 'never' });
    const expB64 = await base64(exp.file);
    exp.release();
    const previews = [];
    const { start } = AudioBufferSourceNode.prototype;
    try {
      for (const fromUs of starts) {
        const chunks = [];
        let gotSamples = 0;
        let pb = null;
        AudioBufferSourceNode.prototype.start = function (when, offset) {
          const ch0 = this.buffer.getChannelData(0).slice();
          chunks.push(ch0);
          gotSamples += ch0.length;
          const ret = start.call(this, when, offset);
          if (gotSamples >= 14400) queueMicrotask(() => pb?.stop());
          return ret;
        };
        pb = reel.play(joinEdit, { fromUs, sounds, onPicture: (p) => p.close() });
        await pb.done;
        const total = Math.min(gotSamples, 14400);
        const pcm = new Float32Array(total);
        let at = 0;
        for (const ch of chunks) {
          const n = Math.min(ch.length, total - at);
          pcm.set(ch.subarray(0, n), at);
          at += n;
        }
        previews.push({ fromUs, pcm: await base64(new Blob([pcm])) });
      }
    } finally {
      AudioBufferSourceNode.prototype.start = start;
      await reel.close();
      for (const m of [a, b, c, bgm]) await m.close();
      eng.close();
    }
    return { expB64, previews };
  }, joinEdit, [1_600_000, 3_200_000, 5_000_000]);
  await writeFile(join(dir, 'duck-joined.mp4'), Buffer.from(joinRes.expB64, 'base64'));
  const pcmJoin = await decodeLeft(join(dir, 'duck-joined.mp4'));
  for (const { fromUs, pcm: b64 } of joinRes.previews) {
    const buf = Buffer.from(b64, 'base64');
    const prevPcm = new Float32Array(buf.buffer, buf.byteOffset, buf.byteLength / 4);
    const expSample = Math.round((fromUs * SR) / S);
    const diff = Math.abs(musicDbAt(prevPcm, 2400) - musicDbAt(pcmJoin, expSample + 2400));
    assert.ok(diff <= 0.5, `joined reel start=${fromUs / S}s: diff ${diff.toFixed(2)} dB`);
  }

  // 6. Two-threshold hysteresis + bracketing warmup: 1 s loud speech followed by 5 s steady -35.5 dBFS stereo tone
  // (hovering inside the -37..-34 dBFS band) must stay solidly ducked with zero pumping in export, AND mid-clip
  // playback at 4.5 s (where 1 s lookback alone cannot decide, widening to 4 s -> 0.5 s) must match export within 0.5 dB.
  const amp355 = (10 ** (-35.5 / 20) * Math.SQRT2).toFixed(6);
  const subExpr = `(0.28*between(t,0,1)+${amp355}*between(t,1,6))*sin(2*PI*1440*t)`;
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=6',
    '-f', 'lavfi', '-i', `aevalsrc='${subExpr}|${subExpr}':s=48000:d=6`,
    '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'aac', '-b:a', '128k', '-ac', '2', '-ar', '48000',
    join(dir, 'duck-subthresh.mp4'),
  );
  const expSub = await exported('duck-subthresh.mp4', 'duck-subthresh-out.mp4', {}, { sounds: [{ name: 'duck-bgm.wav', duck: true }] });
  const pcmSub = await decodeLeft(expSub.path);
  for (const sec of [1.5, 2.5, 3.5, 4.5, 5.2]) {
    const drop = musicDbAt(pcmSub, Math.round(sec * SR)) - fullMusicDb;
    assert.ok(drop <= -11.0, `hysteresis must hold steady -35.5 dBFS ducked at ${sec}s: ${drop.toFixed(2)} dB`);
  }
  const prevSub = await capturePreview('duck-subthresh.mp4', {}, { duck: true }, [4_500_000]);
  const subBuf = Buffer.from(prevSub[0].pcm, 'base64');
  const subPcm = new Float32Array(subBuf.buffer, subBuf.byteOffset, subBuf.byteLength / 4);
  const subDiff = Math.abs(musicDbAt(subPcm, 2400) - musicDbAt(pcmSub, Math.round(4.5 * SR) + 2400));
  assert.ok(subDiff <= 0.5, `steady -35.5 dBFS mid-clip play vs export diff ${subDiff.toFixed(2)} dB`);
  assert.ok(musicDbAt(subPcm, 0) - fullMusicDb <= -11.0, 'mid-clip play on steady -35.5 dBFS must stay ducked');
});

test('a part reaching a short audio tail pads to its video length so later parts stay on time (1x, 2x, 0.5x)', async () => {
  const SR = 48000;
  const decodeMono = async (path) => {
    const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', path, '-vn', '-af', `aformat=sample_fmts=fltp:sample_rates=${SR}:channel_layouts=mono`, '-f', 'f32le', 'pipe:1'], {
      encoding: 'buffer', maxBuffer: 1 << 26,
    });
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  const makeClip = async (name, rate, lessSec) => {
    const p = join(dir, name);
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=4',
      '-f', 'lavfi', '-i', `anoisesrc=color=pink:seed=7:r=${rate}:a=0.4:d=${(4 - lessSec).toFixed(3)}`,
      '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'aac', '-b:a', '128k', '-ac', '2', '-ar', String(rate), p,
    );
    return decodeMono(p);
  };
  const src48Short = await makeClip('tail-48-short.mp4', 48000, 0.08);
  const src48Full = await makeClip('tail-48-full.mp4', 48000, 0);
  const src44Short = await makeClip('tail-44-short.mp4', 44100, 0.06);
  const END = { startUs: 2 * S, endUs: 4 * S };
  const LAST = { startUs: 0.5 * S, endUs: 2.5 * S };

  const cases = [
    { label: '1x alone (0.08s short)', file: 'tail-48-short.mp4', src: src48Short, parts: [END, LAST], mixed: false },
    { label: '1x mixed x2 (0.08s short)', file: 'tail-48-short.mp4', src: src48Short, parts: [END, END, LAST], mixed: true },
    { label: '2x (0.08s short)', file: 'tail-48-short.mp4', src: src48Short, parts: [{ ...END, speed: 2 }, LAST], mixed: false },
    { label: '0.5x (0.08s short)', file: 'tail-48-short.mp4', src: src48Short, parts: [{ ...END, speed: 0.5 }, LAST], mixed: false },
    { label: '0.5x (equal length, atempo tail)', file: 'tail-48-full.mp4', src: src48Full, parts: [{ ...END, speed: 0.5 }, LAST], mixed: false },
    { label: '44.1kHz 1x mixed (0.06s short)', file: 'tail-44-short.mp4', src: src44Short, parts: [END, LAST], mixed: true },
  ];

  for (const [idx, c] of cases.entries()) {
    const out = await exported(
      c.file,
      `tail-out-${idx}.mp4`,
      { parts: c.parts },
      c.mixed ? { sounds: [{ name: c.file, volume: 0 }] } : {},
    );
    const heard = await decodeMono(out.path);
    const beginsSec = c.parts.slice(0, -1).reduce((sum, { startUs, endUs, speed = 1 }) => sum + (endUs - startUs) / speed / S, 0);
    const at = Math.round((beginsSec + 0.4) * SR);
    const from = Math.round((0.5 + 0.4) * SR);
    const win = Math.round(1.0 * SR);
    let best = [-1, 0];
    for (let d = Math.round(-0.15 * SR); d <= Math.round(0.15 * SR); d += 4) {
      let s = 0, a = 0, b = 0;
      for (let i = 0; i < win; i += 19) {
        const p = c.src[from + i], q = heard[at + i + d] ?? 0;
        s += p * q; a += p * p; b += q * q;
      }
      s /= Math.sqrt(a * b) || 1;
      if (s > best[0]) best = [s, d];
    }
    const ms = (best[1] / SR) * 1000;
    assert.ok(best[0] >= 0.7 && Math.abs(ms) <= 8, `${c.label}: offset ${ms.toFixed(1)} ms (corr ${best[0].toFixed(2)})`);
  }
});

test('sound whose times lie beside its samples is not torn to pieces: every second packet 12 ms late sounds like the even film', async () => {
  const SR = 48000;
  const at = (name) => join(dir, name);
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=4', '-f', 'lavfi', '-i', `anoisesrc=color=pink:seed=7:r=${SR}:a=0.4:d=4`,
    '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'aac', '-b:a', '128k', '-ac', '2', at('times-even.mp4'),
  );
  // As in WMV, where the times of the packets lie up to 0.05 s beside the samples, now before and now behind them. (0 is the
  // encoder's lead-in and 1 the first that is heard, which stays where it was.)
  await ffmpeg('-i', at('times-even.mp4'), '-c', 'copy', '-bsf:a', 'setts=ts=TS+if(gt(N\\,1)*mod(N\\,2)\\,576\\,0)', at('times-uneven.mp4'));
  const heard = async (name, out, edit, options) => {
    const { path } = await exported(name, out, edit, options);
    const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', path, '-vn', '-af', `aformat=sample_fmts=fltp:sample_rates=${SR}:channel_layouts=mono`, '-f', 'f32le', 'pipe:1'], { encoding: 'buffer', maxBuffer: 1 << 26 });
    return new Float32Array(stdout.buffer.slice(stdout.byteOffset, stdout.byteOffset + stdout.byteLength));
  };
  const cases = {
    whole: () => [{ volume: 0.9 }],
    'only split': () => [{ volume: 0.9, parts: [{ startUs: 0, endUs: 1.32 * S }, { startUs: 1.32 * S, endUs: 4 * S }] }],
    'as music': (name) => [{ volume: 0 }, { sounds: [{ name, volume: 0.9 }] }],
    'at a third': () => [{ volume: 0.9, parts: [{ startUs: 0, endUs: 1.3 * S, speed: 0.33 }] }],
    'at a tenth, with its pitch': () => [{ volume: 0.9, parts: [{ startUs: 0, endUs: 0.4 * S, speed: 0.1, keepPitch: false }] }],
  };
  for (const [what, how] of Object.entries(cases)) {
    const a = await heard('times-even.mp4', `times-even-${what.replaceAll(' ', '-')}.mp4`, ...how('times-even.mp4'));
    const b = await heard('times-uneven.mp4', `times-uneven-${what.replaceAll(' ', '-')}.mp4`, ...how('times-uneven.mp4'));
    let [all, apart] = [0, 0];
    for (let i = 0; i < 3.8 * SR; i++) {
      all += a[i] ** 2;
      apart += (a[i] - (b[i] ?? 0)) ** 2;
    }
    assert.ok(all > 1 && apart < all / 100, `${what}: ${(10 * Math.log10(apart / all)).toFixed(1)} dB apart`);
  }
});

test('sound that is late once and stays so has a hole before it, however short, and what wavers or drifts has none', async () => {
  const [RATE, WINDOW, WITHIN] = [8000, 240, 1040]; // what is compared: 30 ms, up to 0.13 s beside where they belong
  const FRAME = 1024;
  const at = (name) => join(dir, name);
  const waveAt = async (path) => {
    const { stdout } = await ffmpeg('-i', path, '-vn', '-ac', '1', '-ar', `${RATE}`, '-f', 'f32le', '-');
    return new Float32Array(stdout.buffer.slice(stdout.byteOffset, stdout.byteOffset + stdout.length));
  };
  const loudOf = (wave) => Math.sqrt(wave.reduce((sum, x) => sum + x * x, 0));
  /** How far beside `due` the piece of `source` from `from` on is heard in `wave`, in ms. */
  const beside = (source, from, wave, due) => {
    const piece = source.subarray(from, from + WINDOW);
    let best = [-1, NaN];
    for (let lag = -WITHIN; lag <= WITHIN; lag++) {
      const there = wave.subarray(Math.max(0, due + lag), Math.max(0, due + lag) + WINDOW);
      if (there.length < WINDOW) continue;
      const alike = piece.reduce((sum, x, i) => sum + x * there[i], 0) / (loudOf(piece) * loudOf(there) + 1e-9);
      if (alike > best[0]) best = [alike, lag];
    }
    return best[0] < 0.8 ? NaN : (best[1] * 1000) / RATE;
  };
  // Noise, of which each piece is found again wherever it is. `late` says in ms how late packet N of `frame` samples is.
  const film = (name, rate, late, frame = FRAME) => ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25:d=3', '-f', 'lavfi', '-i', `anoisesrc=color=pink:seed=7:r=${rate}:a=0.5:d=3`,
    '-c:v', 'mpeg4', '-q:v', '5', '-af', `asetnsamples=${frame}`, '-c:a', 'pcm_s16le', '-bsf:a', `setts=ts=TS+(${late.replaceAll(',', '\\,')})/1000/TB`, '-shortest', at(name));
  /**
   * Says of each piece of the film's sound that is all in one of `parts` how far beside its place it is in an export of them, or in the one that is
   * at `path` and has them from `beginsAt` seconds on; `lateOf(n)` is how late packet n is.
   */
  const heard = async (name, rate, parts, lateOf, { by = 'ffmpeg', path, beginsAt = 0, frame = FRAME } = {}) => {
    const [source, wave] = await Promise.all([waveAt(at(name)), waveAt(path ?? (await exported(name, 'heard.mp4', { parts }, { copy: 'never' }, by)).path)]);
    const found = [];
    for (const { startUs, endUs } of parts) {
      for (let s = 0.02; s < source.length / RATE - 0.05; s += 0.05) {
        const lateMs = lateOf(Math.floor((s * rate) / frame));
        if (lateMs !== lateOf(Math.floor(((s + WINDOW / RATE) * rate) / frame))) continue; // the hole is in there
        const fileS = s + lateMs / 1000;
        if (fileS * S < startUs || (fileS + WINDOW / RATE) * S > endUs) continue;
        found.push({ s: +s.toFixed(2), off: beside(source, Math.round(s * RATE), wave, Math.round((beginsAt + fileS - startUs / S) * RATE)) });
      }
      beginsAt += (endUs - startUs) / S;
    }
    return found;
  };
  const wrong = [];
  const check = (what, found, atMost, atLeast) => {
    assert.ok(found.length >= atLeast, `${what}: ${found.length} pieces`);
    const off = found.filter((one) => !(Math.abs(one.off) <= atMost));
    if (process.env.LOOK) console.log(`${what}: ${found.length} pieces, ${off.length} off: ${JSON.stringify(off.slice(0, 6))}`);
    if (off.length > 0) wrong.push(`${what}: ${off.length} of ${found.length}, ${JSON.stringify(off.slice(0, 4))}`);
  };
  const all = [{ startUs: 0, endUs: 3 * S }];
  // Of holes up to 10 ms nobody asks more than that what is behind them is no further off.
  for (const [rate, frame] of [[44100, 50], [22050, 25]]) for (const ms of [3, 8, 10, 11, 19, 24, 40, 77, 99, 101]) {
    await film('short-gap.mkv', rate, `gte(N,${frame})*${ms}`);
    check(`${ms} ms at ${rate} Hz`, await heard('short-gap.mkv', rate, all, (n) => (n >= frame ? ms : 0)), ms > 10 ? 3 : 11, 40);
  }
  // Right behind the first packet, as a phone has it, and two of them.
  for (const [what, late, lateOf] of [
    ['behind the first packet', 'gte(N,1)*77', (n) => (n >= 1 ? 77 : 0)],
    ['two', 'gte(N,30)*40+gte(N,80)*77', (n) => (n >= 30 ? 40 : 0) + (n >= 80 ? 77 : 0)],
  ]) {
    await film('short-gap.mkv', 44100, late);
    for (const by of ['ffmpeg', 'browser']) check(`${what}, ${by}`, await heard('short-gap.mkv', 44100, all, lateOf, { by }), 3, 40);
  }
  // In packets of 3 ms, of which more come in a tenth of a second than wait to be told from a hole.
  await film('short-gap.mkv', 44100, 'gte(N,400)*77', 128);
  check('in small packets', await heard('short-gap.mkv', 44100, all, (n) => (n >= 400 ? 77 : 0), { frame: 128 }), 3, 40);
  // Cuts on both sides of it, near and within: it lies from 1.161 to 1.238 s.
  await film('short-gap.mkv', 44100, 'gte(N,50)*77');
  const holeUs = Math.round((50 * FRAME * S) / 44100);
  for (const [what, parts] of Object.entries({
    'the part ends 60 ms behind it': [[0.5 * S, holeUs + 137_000], [2 * S, 2.8 * S]],
    'the part ends in it': [[0.5 * S, holeUs + 30_000], [2 * S, 2.8 * S]],
    'the part begins 40 ms before it': [[2 * S, 2.8 * S], [holeUs - 40_000, 2 * S]],
    'the part begins in it': [[2 * S, 2.8 * S], [holeUs + 30_000, 2 * S]],
    'split before it': [[0.5 * S, S], [S, 2.8 * S]],
    'split in it': [[0.5 * S, holeUs + 30_000], [holeUs + 30_000, 2.8 * S]],
    'split 30 ms behind it': [[0.5 * S, holeUs + 107_000], [holeUs + 107_000, 2.8 * S]],
    '60 ms before it are cut out': [[0.2 * S, S], [1.06 * S, 2.8 * S]],
  })) check(what, await heard('short-gap.mkv', 44100, parts.map(([startUs, endUs]) => ({ startUs, endUs })), (n) => (n >= 50 ? 77 : 0)), 3, 20);
  // Times that lie up to 15 ms beside the samples, now before and now behind them, for a packet or for 0.2 s, those of three packets that are
  // late together, and those of a clock that is 5 ms a second slow: nothing is put in between.
  for (const [what, late] of [['late for a moment', 'between(N,50,52)*20'], ['wavers', '15*sin(N*N)'], ['wavers for longer', '15*(1-mod(floor(N/8)+1,3))'], ['drifts', 'N*0.116']]) {
    await film('wavers.mkv', 44100, late);
    check(what, await heard('wavers.mkv', 44100, all, () => 0), 1, 50);
    // What one file is like says nothing of another.
    if (what !== 'wavers') continue;
    const [before, behind] = [{ startUs: 0, endUs: 2 * S }, { startUs: 0.5 * S, endUs: 2.8 * S }];
    const { path } = await exportedReel(['wavers.mkv', 'short-gap.mkv'], 'heard.mp4', { parts: [{ file: 1, ...before }, { file: 2, ...behind }] }, { by: 'ffmpeg', copy: 'never' });
    check('behind a film that wavers', await heard('short-gap.mkv', 44100, [behind], (n) => (n >= 50 ? 77 : 0), { path, beginsAt: 2 }), 3, 30);
  }
  assert.deepEqual(wrong, []);
});

test('sounds with speech: true duck music alongside video speech and match mid-clip playback', async () => {
  const SR = 48_000;
  // Base video with speech only in [0.5, 2.0) s (1440 Hz), silent video, PiP voice (1920 Hz, 2 s), and music (400 Hz, 8 s).
  await Promise.all([
    ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=8',
      '-f', 'lavfi', '-i', `aevalsrc='0.28*sin(2*PI*1440*t)*between(t,0.5,2.0)':s=${SR}:d=8`,
      '-c:v', 'mpeg4', '-q:v', '5', '-c:a', 'aac', '-b:a', '128k', '-ac', '2', '-ar', String(SR),
      join(dir, 'sp-base.mp4'),
    ),
    ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=25:d=8',
      '-c:v', 'mpeg4', '-q:v', '5', '-an',
      join(dir, 'sp-silent.mp4'),
    ),
    ffmpeg(
      '-f', 'lavfi', '-i', `aevalsrc='0.28*sin(2*PI*1920*t)':s=${SR}:d=2`,
      '-c:a', 'pcm_s16le', '-ac', '2', '-ar', String(SR),
      join(dir, 'sp-pip.wav'),
    ),
    ffmpeg(
      '-f', 'lavfi', '-i', `aevalsrc='0.18*sin(2*PI*400*t)':s=${SR}:d=8`,
      '-c:a', 'pcm_s16le', '-ac', '2', '-ar', String(SR),
      join(dir, 'sp-bgm.wav'),
    ),
  ]);

  const decodeLeft = async (mp4Path) => {
    const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', mp4Path, '-vn', '-ar', String(SR), '-af', 'pan=mono|c0=c0', '-f', 'f32le', 'pipe:1'], {
      encoding: 'buffer', maxBuffer: 1 << 26,
    });
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  const musicDbAt = (pcm, at, n = 4800) => {
    let re = 0, im = 0;
    const w = (2 * Math.PI * 400) / SR;
    for (let i = 0; i < n && at + i < pcm.length; i++) {
      const s = pcm[at + i];
      re += s * Math.cos(w * i);
      im += s * Math.sin(w * i);
    }
    return 20 * Math.log10(Math.hypot(re, im) / (n / 2) + 1e-12);
  };

  // Baseline: silent video + music (duck: true), no speech -> full music level.
  const baseExp = await exported('sp-silent.mp4', 'sp-base-bgm.mp4', {}, { sounds: [{ name: 'sp-bgm.wav', duck: true }] });
  const fullDb = musicDbAt(await decodeLeft(baseExp.path), 1 * SR);

  // 1. Silent base video + PiP speech: true starting at 0 s (0..2 s) + music (duck: true).
  const exp1 = await exported('sp-silent.mp4', 'sp-out-1.mp4', {}, {
    sounds: [{ name: 'sp-pip.wav', atUs: 0, speech: true }, { name: 'sp-bgm.wav', duck: true }],
  });
  const pcm1 = await decodeLeft(exp1.path);
  assert.ok(musicDbAt(pcm1, 1 * SR) - fullDb <= -11.0, `silent base + speech:true must duck at 1s: ${(musicDbAt(pcm1, 1 * SR) - fullDb).toFixed(2)} dB`);
  assert.ok(Math.abs(musicDbAt(pcm1, 3.5 * SR) - fullDb) <= 0.8, `silent base + speech:true must recover at 3.5s: ${(musicDbAt(pcm1, 3.5 * SR) - fullDb).toFixed(2)} dB`);

  // 2. Both base video (0.5..2.0 s) and delayed PiP speech: true (4.0..6.0 s) speaking -> ducked during BOTH windows, full in between and after.
  const exp2 = await exported('sp-base.mp4', 'sp-out-2.mp4', {}, {
    sounds: [{ name: 'sp-pip.wav', atUs: 4 * S, speech: true }, { name: 'sp-bgm.wav', duck: true }],
  });
  const pcm2 = await decodeLeft(exp2.path);
  assert.ok(musicDbAt(pcm2, 1.2 * SR) - fullDb <= -11.0, `both speaking: base window must duck: ${(musicDbAt(pcm2, 1.2 * SR) - fullDb).toFixed(2)} dB`);
  assert.ok(Math.abs(musicDbAt(pcm2, 3.2 * SR) - fullDb) <= 0.8, `both speaking: gap before delayed PiP must stay full: ${(musicDbAt(pcm2, 3.2 * SR) - fullDb).toFixed(2)} dB`);
  assert.ok(musicDbAt(pcm2, 4.8 * SR) - fullDb <= -11.0, `both speaking: delayed PiP window must duck: ${(musicDbAt(pcm2, 4.8 * SR) - fullDb).toFixed(2)} dB`);
  assert.ok(Math.abs(musicDbAt(pcm2, 7.2 * SR) - fullDb) <= 0.8, `both speaking: after delayed PiP must recover: ${(musicDbAt(pcm2, 7.2 * SR) - fullDb).toFixed(2)} dB`);

  // 3. Control: same delayed PiP WITHOUT speech: true does NOT duck music.
  const expCtrl = await exported('sp-silent.mp4', 'sp-out-ctrl.mp4', {}, {
    sounds: [{ name: 'sp-pip.wav', atUs: 4 * S }, { name: 'sp-bgm.wav', duck: true }],
  });
  const pcmCtrl = await decodeLeft(expCtrl.path);
  assert.ok(Math.abs(musicDbAt(pcmCtrl, 4.8 * SR) - fullDb) <= 0.8, 'without speech:true, added sound must not duck music');

  // 4. Mid-clip playback matches export on BOTH silent base + delayed PiP AND base + delayed PiP (including during PiP & hold).
  const capturePreview = (videoName, soundSpecs, starts) => page.run(async (videoName, soundSpecs, starts) => {
    const eng = new Engine();
    const media = await eng.open(await bytes(videoName));
    const opened = await Promise.all(soundSpecs.map(async (s) => ({ ...s, media: await eng.open(await bytes(s.name)) })));
    const sounds = opened.map(({ name: _, ...rest }) => rest);
    const out = [];
    const { start } = AudioBufferSourceNode.prototype;
    try {
      for (const fromUs of starts) {
        const chunks = [];
        let gotSamples = 0;
        let pb = null;
        AudioBufferSourceNode.prototype.start = function (when, offset) {
          const ch0 = this.buffer.getChannelData(0).slice();
          chunks.push(ch0);
          gotSamples += ch0.length;
          const ret = start.call(this, when, offset);
          if (gotSamples >= 14400) queueMicrotask(() => pb?.stop());
          return ret;
        };
        pb = media.play({}, { fromUs, sounds, onPicture: (p) => p.close() });
        await pb.done;
        const total = Math.min(gotSamples, 14400);
        const pcm = new Float32Array(total);
        let at = 0;
        for (const ch of chunks) {
          const n = Math.min(ch.length, total - at);
          pcm.set(ch.subarray(0, n), at);
          at += n;
        }
        out.push({ fromUs, pcm: await base64(new Blob([pcm])) });
      }
    } finally {
      AudioBufferSourceNode.prototype.start = start;
      for (const o of opened) await o.media.close();
      await media.close();
      eng.close();
    }
    return out;
  }, videoName, soundSpecs, starts);

  // Silent base + PiP at 0..2 s: check mid-PiP (1.2 s) and hold tail (2.15 s).
  for (const { fromUs, pcm: b64 } of await capturePreview('sp-silent.mp4', [{ name: 'sp-pip.wav', atUs: 0, speech: true }, { name: 'sp-bgm.wav', duck: true }], [1_200_000, 2_150_000])) {
    const buf = Buffer.from(b64, 'base64');
    const prevPcm = new Float32Array(buf.buffer, buf.byteOffset, buf.byteLength / 4);
    const diff = Math.abs(musicDbAt(prevPcm, 2400) - musicDbAt(pcm1, Math.round((fromUs * SR) / S) + 2400));
    assert.ok(diff <= 0.5, `silent base + speech:true start=${fromUs / S}s: diff ${diff.toFixed(2)} dB`);
    assert.ok(musicDbAt(prevPcm, 0) - fullDb <= -11.0, `silent base + speech:true start=${fromUs / S}s must not pop loud`);
  }
  // Base speech + delayed PiP at 4..6 s: check mid-base (1.2 s), mid-gap (3.2 s), mid-PiP (5.0 s), post-PiP hold (6.15 s).
  for (const { fromUs, pcm: b64 } of await capturePreview('sp-base.mp4', [{ name: 'sp-pip.wav', atUs: 4 * S, speech: true }, { name: 'sp-bgm.wav', duck: true }], [1_200_000, 3_200_000, 5_000_000, 6_150_000])) {
    const buf = Buffer.from(b64, 'base64');
    const prevPcm = new Float32Array(buf.buffer, buf.byteOffset, buf.byteLength / 4);
    const diff = Math.abs(musicDbAt(prevPcm, 2400) - musicDbAt(pcm2, Math.round((fromUs * SR) / S) + 2400));
    assert.ok(diff <= 0.5, `both speaking start=${fromUs / S}s: diff ${diff.toFixed(2)} dB`);
  }
});

test('surface readViaCanvas reads multi-strip frames without seams, pre-scales safely, and preserves matrix on fallback', async () => {
  await tallFile();
  // 1. Direct push() verification across 3 strips (height 600 > 2*256): exact byte parity, scaled target + BT.709 preservation, and context-lost fallback to full copyTo.
  const direct = await page.run(async () => {
    const { clearScratch, push } = await import('/src/transcode.js');
    const [w, h] = [64, 600]; // spans 3 strips: [0..256), [256..512), [512..600)
    const rgba = new Uint8Array(w * h * 4);
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) {
        const i = (y * w + x) * 4;
        rgba[i] = (x * 4) & 255;
        rgba[i + 1] = Math.round((y * 255) / (h - 1));
        rgba[i + 2] = ((x + y) * 3) & 255;
        rgba[i + 3] = 255;
      }
    }
    const vf = new VideoFrame(rgba, { format: 'RGBA', codedWidth: w, codedHeight: h, timestamp: 0 });
    try {
      const expected = new Uint8Array(w * h * 4);
      await vf.copyTo(expected, { format: 'RGBA', rect: vf.visibleRect });
      let copyCalls = 0;
      const origCopyTo = vf.copyTo.bind(vf);
      Object.defineProperty(vf, 'format', { value: null, configurable: true });
      Object.defineProperty(vf, 'copyTo', {
        value: async (buf, opts) => { copyCalls++; return origCopyTo(buf, opts); },
        configurable: true,
      });
      // Unscaled 3-strip readback with padded stride must match copyTo byte for byte across all 600 rows (including y=255..257 and y=511..513).
      const stride = w * 4 + 16;
      const heap = new Uint8Array(stride * h + 64);
      const scratch = {};
      await push({ heap }, { frame: () => [{ offset: 32, stride }], push: () => {} }, vf, 1000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, scratch, null);
      let maxDiff = 0;
      for (let y = 0; y < h; y++) {
        for (let b = 0; b < w * 4; b++) {
          const d = Math.abs(heap[32 + y * stride + b] - expected[y * w * 4 + b]);
          if (d > maxDiff) maxDiff = d;
        }
      }
      // Scaled readback from 720p+ source to <720p target allocates scaled frame, preserves BT.709 matrix (said=1), and low-pass filters moving period-3 stripes without flicker.
      const stripeMeans = [];
      for (let shift = 0; shift < 3; shift++) {
        const [sw, sh] = [96, 720];
        const buf = new Uint8Array(sw * sh * 4);
        for (let y = 0; y < sh; y++) {
          for (let x = 0; x < sw; x++) {
            const v = (x + shift) % 3 === 0 ? 216 : 16;
            const p = (y * sw + x) * 4;
            buf[p] = buf[p + 1] = buf[p + 2] = v;
            buf[p + 3] = 255;
          }
        }
        const vfStripe = new VideoFrame(buf, { format: 'RGBA', codedWidth: sw, codedHeight: sh, timestamp: shift * 33333 });
        Object.defineProperty(vfStripe, 'format', { value: null, configurable: true });
        try {
          const outW = 32, outH = 240;
          const heapS = new Uint8Array(outW * outH * 4);
          await push(
            { heap: heapS },
            { frame: (fmt, fw, fh) => [{ offset: 0, stride: fw * 4 }], push: () => {} },
            vfStripe, shift * 33333, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, {}, { width: outW, height: outH },
          );
          let sum = 0;
          for (let i = 0; i < outW * outH; i++) sum += heapS[i * 4];
          stripeMeans.push(sum / (outW * outH));
        } finally {
          vfStripe.close();
        }
      }
      const vfTall = new VideoFrame(new Uint8Array(32 * 720 * 4).fill(180), { format: 'RGBA', codedWidth: 32, codedHeight: 720, timestamp: 0 });
      let tallAlloc = null;
      let tallPushed = null;
      let fallbackAllocs = [];
      let fallbackCopies = 0;
      try {
        const origTallCopy = vfTall.copyTo.bind(vfTall);
        Object.defineProperty(vfTall, 'format', { value: null, configurable: true });
        Object.defineProperty(vfTall, 'copyTo', {
          value: async (buf, opts) => { fallbackCopies++; return origTallCopy(buf, opts); },
          configurable: true,
        });
        const heapScaled = new Uint8Array(16 * 360 * 4 + 64);
        await push(
          { heap: heapScaled },
          { frame: (fmt, fw, fh) => { tallAlloc = [fmt, fw, fh]; return [{ offset: 0, stride: fw * 4 }]; }, push: (...args) => { tallPushed = args; } },
          vfTall, 2000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, {}, { width: 16, height: 360 },
        );
        // Context-lost during scaled readViaCanvas must re-allocate full srcW x srcH layout before falling back to copyTo.
        const heapFb = new Uint8Array(32 * 720 * 4 + 64);
        const lostScratch = {
          glFailed: true,
          canvas: { width: 32, height: 720 },
          ctx: {
            lost: false,
            isContextLost() { return this.lost; },
            drawImage() {},
            getImageData() { this.lost = true; return { data: new Uint8ClampedArray(32 * 256 * 4) }; },
          },
        };
        await push(
          { heap: heapFb },
          { frame: (fmt, fw, fh) => { fallbackAllocs.push([fmt, fw, fh]); return [{ offset: 0, stride: fw * 4 }]; }, push: () => {} },
          vfTall, 3000, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, lostScratch, { width: 16, height: 360 },
        );
      } finally {
        vfTall.close();
      }
      // GL error injection (upload & readPixels) and oversized dimensions (> MAX_TEXTURE_SIZE) must never commit stale GPU pixels.
      let glErrorBad = 0;
      const glScratch = {};
      const checkSolid = async (w, h, tw, th, val) => {
        const px = new Uint32Array(w * h).fill(0xff000000 + val);
        const v = new VideoFrame(px, { format: 'RGBA', codedWidth: w, codedHeight: h, timestamp: 0 });
        Object.defineProperty(v, 'format', { value: null, configurable: true });
        const hp = new Uint8Array(tw * th * 4).fill(0xab);
        try {
          await push({ heap: hp }, { frame: (fmt, fw, fh) => [{ offset: 0, stride: fw * 4 }], push: () => {} }, v, 0, 33333, { hdr: { primaries: 9, transfer: 18 }, matrix: 9, onlyBrowser: false }, glScratch, { width: tw, height: th });
          for (let i = 0; i < tw * th * 4; i += 4) if (Math.abs(hp[i] - val) > 1 || hp[i + 1] > 1 || hp[i + 2] > 1) glErrorBad++;
        } finally {
          v.close();
        }
      };
      await checkSolid(128, 320, 64, 300, 45);
      if (glScratch.gl) {
        const origSub = glScratch.gl.texSubImage2D;
        glScratch.gl.texSubImage2D = function (...args) { args[2] = 1; return origSub.apply(this, args); };
        try { await checkSolid(128, 320, 64, 300, 210); } finally { delete glScratch.gl.texSubImage2D; }
        const origRead = glScratch.gl.readPixels;
        glScratch.gl.readPixels = function (...args) { if (args[1] === 256) args[3]++; return origRead.apply(this, args); };
        try { await checkSolid(128, 320, 64, 300, 155); } finally { delete glScratch.gl.readPixels; }
      }
      clearScratch(glScratch);
      return { copyCalls, maxDiff, stripeMeans, tallAlloc, tallPushed, fallbackAllocs, fallbackCopies, glErrorBad };
    } finally {
      vf.close();
    }
  });
  assert.equal(direct.copyCalls, 0);
  assert.equal(direct.maxDiff, 0, '3-strip readViaCanvas must be bit-identical to copyTo across strip boundaries');
  assert.ok(Math.max(...direct.stripeMeans) - Math.min(...direct.stripeMeans) <= 1.0, `moving period-3 stripe must not flicker across shifts: ${direct.stripeMeans}`);
  assert.ok(direct.stripeMeans.every((m) => Math.abs(m - (216 + 16 + 16) / 3) <= 1.5), `period-3 stripe mean shifted: ${direct.stripeMeans}`);
  assert.deepEqual(direct.tallAlloc, ['rgba', 16, 360]);
  assert.equal(direct.tallPushed[2], 1, 'pre-scaling >=720p BT.2020 surface below 720p must preserve BT.709 matrix');
  assert.deepEqual(direct.fallbackAllocs, [['rgba', 16, 360], ['rgba', 32, 720]]);
  assert.equal(direct.fallbackCopies, 1);
  assert.equal(direct.glErrorBad, 0, 'GL upload/readPixels errors must fall back cleanly without committing stale pixels');

  // 2. End-to-end export on 1280x720 surface (`tall.mp4` with fault:'surface'): scaled (480p) vs full-res 256-row strips (via tiny corner cover).
  const [scaledExp, stripExp] = await Promise.all([
    exported('tall.mp4', 'surface-scaled.mp4', { parts: [{ startUs: 0, endUs: 5e5 }] }, { shortSide: 480, copy: 'never' }, { fault: 'surface' }),
    exported('tall.mp4', 'surface-strip.mp4', {
      parts: [{ startUs: 0, endUs: 5e5 }],
      covers: [{ startUs: 0, endUs: 5e5, x: 0, y: 0, width: 0.02, height: 0.02, look: 'plain' }],
    }, { shortSide: 480, copy: 'never' }, { fault: 'surface' }),
  ]);
  assert.deepEqual([scaledExp.decodedBy, stripExp.decodedBy], ['browser', 'browser']);
  assert.deepEqual([scaledExp.width, scaledExp.height], [stripExp.width, stripExp.height]);
  const [rgbScaled, rgbStrip] = await Promise.all([still(scaledExp.path, 0.2), still(stripExp.path, 0.2)]);
  // Compare bottom 90% (away from the 2% top-left cover): mean RGB difference between direct scaled and 256-row strip readback stays small and seamless.
  const [ew, eh] = [scaledExp.width, scaledExp.height];
  const skipBytes = Math.floor(eh * 0.1) * ew * 3;
  const meanDiff = difference(rgbScaled.subarray(skipBytes), rgbStrip.subarray(skipBytes), 3, 3);
  assert.ok(meanDiff <= 3.5, `scaled vs 256-row strip export mean RGB diff too high: ${meanDiff.toFixed(2)}`);
});

test('a phone lends the screen worker, gives playback priority and still closes the file', async () => {
  await browserFile();
  for (const how of ['idle', 'moving', 'stopping']) {
    const result = await page.run(async (how) => {
      const engine = new Engine();
      engine.compact = true;
      const Real = Worker;
      try {
        window.Worker = class extends Real {
          constructor(url, options) { super('/test/borrow.js', options); }
        };
        engine.screen.spawn();
      } finally {
        window.Worker = Real;
      }
      try {
        const media = await engine.open(await bytes('h264.mp4'));
        const { worker } = engine.screen;
        const told = (key) => new Promise((resolve, reject) => {
          const timer = setTimeout(() => reject(new Error(`no ${key} message while ${how}`)), 30_000);
          worker.addEventListener('message', function answer({ data }) {
            if (!data[key]) return;
            clearTimeout(timer);
            worker.removeEventListener('message', answer);
            resolve(data);
          });
        });
        (await media.frame(0)).close();
        let pending;
        if (how !== 'idle') {
          const queued = told('queued');
          pending = media.frame(0.5e6);
          await Promise.race([queued, pending.then(() => { throw new Error('the still did not queue'); })]);
        }
        const playing = media.play({}, { onPicture: (image) => image.close() });
        if (engine.player.worker !== worker) throw new Error('the player did not borrow the screen worker');
        engine.player.pinned = true; // inspect it even after playback stops
        if (how === 'moving') playing.tellPlayhead(0, true);
        else playing.stop();
        if (pending) (await pending).close();
        playing.stop();
        await playing.done;
        await media.close();
        const checked = told('checked');
        worker.postMessage({ op: 'check' });
        return await checked;
      } finally {
        engine.close();
      }
    }, how);
    assert.equal(result.resumed, how === 'idle' ? undefined : how, 'start the still on the first tick or on stop, without waiting for a timeout');
    if (how !== 'stopping') assert.ok(result.released, 'let go of the still’s textures while playing');
    assert.ok(result.closed, 'close the preview on the borrowed worker');
  }
});

test('a phone can use the player for a still after the film ends, but not after a cancelled start', async () => {
  await browserFile();
  const result = await page.run(async () => {
    const engine = new Engine();
    engine.compact = true;
    const Real = Worker;
    try {
      window.Worker = class extends Real {
        constructor(url, options) { super('/test/borrow.js', options); }
      };
      engine.player.spawn();
    } finally {
      window.Worker = Real;
    }
    try {
      const media = await engine.open(await bytes('h264.mp4'));
      const play = () => media.play({ parts: [{ startUs: 0, endUs: 200_000 }] }, { onPicture: (image) => image.close() });
      const { worker } = engine.player;
      let offers = 0;
      worker.addEventListener('message', ({ data }) => {
        if (data.id === undefined && data.canShare) offers++;
      });
      // Interrupt play in the worker before it has chosen a decoder, then wait for its reply.
      worker.postMessage({ op: 'interrupt' });
      const reason = await play().done.catch((error) => error.reason);
      const cancelled = offers;

      const ended = await play().done;
      (await media.frame(0)).close();
      const back = engine.screen.worker === worker && !engine.player.worker;
      const again = play();
      const lent = engine.player.worker === worker;
      return { reason, cancelled, ended, back, lent, again: await again.done, offers };
    } finally {
      engine.close();
    }
  });
  assert.deepEqual(result, { reason: 'cancelled', cancelled: 0, ended: 'ended', back: true, lent: true, again: 'ended', offers: 1 });
});

test('a phone can go from a still to playing and back on the same worker, and take a still while playing', async () => {
  await browserFile();
  const got = await page.run(async () => {
    const engine = new Engine();
    engine.compact = true;
    try {
      const media = await engine.open(await bytes('h264.mp4'));
      const worker = engine.screen.worker;
      const still = async () => {
        const picture = await media.frame(0.5e6);
        const { width, height } = picture;
        const ctx = new OffscreenCanvas(width, height).getContext('2d');
        ctx.drawImage(picture, 0, 0);
        picture.close();
        return ctx.getImageData(0, 0, width, height).data;
      };
      const pixels = await still();
      const same = (data) => data.length > 0 && data.length === pixels.length && data.every((x, i) => x === pixels[i]);
      const results = [];
      for (let i = 0; i < 2; i++) {
        let after;
        const playback = media.play({}, { onPicture(picture) {
          picture.close();
          playback.stop();
          after = still(); // as soon as the pointer goes down on the timeline
        } });
        const plays = engine.player.worker === worker && !engine.screen.worker;
        const stopped = await playback.done;
        results.push({ plays, stopped, same: same(await after), back: engine.screen.worker === worker && !engine.player.worker });
      }

      // A pending still can finish on the borrowed worker even when playback starts first.
      const pending = still();
      const together = media.play({}, { onPicture: (picture) => picture.close() });
      const shared = engine.player.worker === worker && !engine.screen.worker;
      const own = await pending;
      together.stop();
      await together.done;

      // A whole strip of thumbnails still gets its own worker.
      const again = await still();
      let thumbnails = 0;
      const strip = media.thumbnails([0, 0.5e6], ({ bitmap }) => {
        bitmap.close();
        thumbnails++;
      });
      const beside = engine.player.worker;
      const overlapping = media.play({}, { onPicture: (picture) => picture.close() });
      const separate = !!beside && beside !== worker && engine.player.worker === worker && engine.screen.worker === beside;
      await strip;
      overlapping.stop();
      await overlapping.done;

      // After a strip has kept the workers apart, a play on its own can lend its worker again.
      let resumed;
      const alone = media.play({}, { onPicture(picture) {
        picture.close();
        alone.stop();
        resumed = still();
      } });
      const player = engine.player.worker;
      const noScreen = !engine.screen.worker;
      const timeout = window.setTimeout;
      let idle;
      try {
        window.setTimeout = (fn, ms, ...args) => {
          if (ms !== 1400) return timeout(fn, ms, ...args);
          idle = fn;
          return 0;
        };
        await alone.done;
      } finally {
        window.setTimeout = timeout;
      }
      const returned = same(await resumed) && noScreen && engine.screen.worker === player && !engine.player.worker;
      // Press, move and release without waiting for either the still or the strip.
      const first = media.frame(0);
      const row = media.thumbnails([0, 0.5e6], ({ bitmap }) => {
        bitmap.close();
        thumbnails++;
      });
      idle(); // the press outlasted the idle timer, but the strip is still running
      const moved = still();
      const drawing = [...engine.screen.waiting.values()].some((call) => call.op === 'frame');
      const next = media.play({}, { onPicture: (picture) => picture.close() });
      const warm = drawing && engine.player.worker === player
        && [...engine.screen.waiting.values()].some((call) => call.op === 'thumbnails');
      const cancelled = await first === null;
      const match = same(await moved);
      await row;
      next.stop();
      await next.done;

      // End the idle wait with the strip still running, as at the start of an export.
      const last = media.play({}, { onPicture(picture) {
        picture.close();
        last.stop();
      } });
      await last.done;
      await still();
      const finishing = media.thumbnails([0], ({ bitmap }) => bitmap.close());
      const busy = !!engine.player.worker;
      engine.clearPlayerIdle();
      await finishing;
      const rested = busy && !engine.player.worker && !engine.borrowed;
      await media.close();
      return { results, shared, separate, kept: same(own) && same(again), thumbnails, returned, warm, cancelled, match, rested };
    } finally {
      engine.close();
    }
  });
  assert.deepEqual(got.results, Array(2).fill({ plays: true, stopped: 'stopped', same: true, back: true }));
  assert.ok(got.shared && got.kept, 'play while the last still finishes');
  assert.ok(got.separate && got.thumbnails === 4, 'finish both strips on their own worker');
  assert.ok(got.warm && got.cancelled && got.match, 'skip the old still and resume on the warm worker beside the strip');
  assert.ok(got.returned, 'use the player again after the strip');
  assert.ok(got.rested, 'release the second worker once the last thumbnail arrives');

  // Unlike the browser's decoder, FFmpeg keeps the reference pictures until the job closes.
  const released = await page.run(async () => {
    const engine = new Engine({ prefer: { decode: 'ffmpeg' } });
    engine.compact = true;
    try {
      const media = await engine.open(await bytes('h264.mp4'));
      (await media.frame(0.5e6)).close();
      const before = engine.screen.worker;
      const playback = media.play({}, { onPicture(picture) {
        picture.close();
        playback.stop();
      } });
      await playback.done;
      const player = engine.player.worker;
      const released = before && !engine.screen.worker && before !== player;
      (await media.frame(0.5e6)).close();
      return released && engine.screen.worker !== player;
    } finally {
      engine.close();
    }
  });
  assert.ok(released, 'release the software decoder before playback');
});

test('idle GPU release does not trigger card loss recovery, fires after natural thumbnail idle, and compact mode manages workers lazily', async () => {
  await browserFile();
  // 1. Intentional GPU release across 3 consecutive rest cycles must never increment `losses` (losses > 1 would permanently disable WebGL).
  const cardRes = await runWithCard(async () => {
    const S = 1e6;
    const engine = faulty({ draw: 'card' });
    const media = await engine.open(await bytes('h264.mp4'));
    const cycles = [];
    const edits = [{}, { look: 'warm', brightness: 0.1 }, {}];
    try {
      for (let i = 0; i < edits.length; i++) {
        const before = await engine.counts('screen');
        const pic = await media.frame((0.5 + i * 0.4) * S, { edit: edits[i] });
        const ok = pic !== null && pic.width > 0 && pic.height > 0;
        pic?.close();
        const after = await engine.counts('screen');
        cycles.push({ ok, drawnDelta: after.drawn - before.drawn, copiedDelta: after.copied - before.copied });
        // Trigger intentional idle GPU release (`WEBGL_lose_context`) between cycles.
        engine.screen.tell('rest');
        await new Promise((r) => setTimeout(r, 80));
      }
      // Natural idle release when thumbnails follow a rested frame in compact mode: must release GPU after 5 s and re-decode cleanly.
      engine.compact = true;
      const beforeThumb = await media.frame(0.5 * S);
      beforeThumb?.close();
      await new Promise((r) => setTimeout(r, 1400));
      await media.thumbnails([0, 0.4 * S], ({ bitmap }) => bitmap?.close());
      await new Promise((r) => setTimeout(r, 4600));
      const cBeforeRe = await engine.counts('screen');
      const afterNatural = await media.frame(0.5 * S, { edit: { brightness: 0.05 } });
      const naturalOk = afterNatural !== null && afterNatural.width > 0;
      afterNatural?.close();
      const cAfterRe = await engine.counts('screen');
      // Desktop mode (`compact = false`) must NOT arm the idle WebGL release timer so slider tweaks stay hot.
      engine.compact = false;
      const beforeDesk = await media.frame(0.5 * S, { edit: { brightness: 0.06 } });
      beforeDesk?.close();
      await new Promise((r) => setTimeout(r, 5500));
      const cBeforeDesk = await engine.counts('screen');
      const afterDesk = await media.frame(0.5 * S, { edit: { brightness: 0.07 } });
      afterDesk?.close();
      const cAfterDesk = await engine.counts('screen');
      // Seamless playback resume after intentional GPU release.
      let played = 0;
      const pb = media.play({ look: 'warm' }, { fromUs: 0.2 * S, onPicture: (p) => { played++; p.close(); if (played >= 3) pb.stop(); } });
      await pb.done;
      return {
        cycles,
        naturalOk,
        naturalRedecoded: cAfterRe.decoded - cBeforeRe.decoded,
        naturalDrawn: cAfterRe.drawn - cBeforeRe.drawn,
        naturalCopied: cAfterRe.copied - cBeforeRe.copied,
        desktopIdleRedecoded: cAfterDesk.decoded - cBeforeDesk.decoded,
        played,
      };
    } finally {
      await media.close();
      engine.close();
    }
  });
  for (const [i, c] of cardRes.cycles.entries()) {
    assert.ok(c.ok && c.drawnDelta > 0 && c.copiedDelta === 0, `cycle ${i} must keep using WebGL without crash fallback: ${JSON.stringify(c)}`);
  }
  assert.ok(cardRes.naturalOk && cardRes.naturalRedecoded > 0 && cardRes.naturalDrawn > 0 && cardRes.naturalCopied === 0,
    `frame + thumbnails + natural 4.6 s idle must release GPU and re-decode via WebGL: ${JSON.stringify(cardRes)}`);
  assert.equal(cardRes.desktopIdleRedecoded, 0, 'desktop compact=false must keep idle frame texture warm');
  assert.ok(cardRes.played >= 3, `playback after idle GPU release must resume seamlessly, got ${cardRes.played} frames`);

  // 2. Desktop keeps workers warm for zero latency regression; compact/mobile mode spawns lazily and stops idle workers across exports (preserving calibration).
  const lifecycle = await page.run(async () => {
    const desktop = new Engine();
    const compact = new Engine();
    compact.compact = true;
    try {
      const dm = await desktop.open(await bytes('h264.mp4'));
      const desktopAfterOpen = {
        screen: desktop.screen.worker !== undefined,
        player: desktop.player.worker !== undefined,
        exporter: desktop.exporter.worker !== undefined,
      };
      const de1 = await dm.export({ parts: [{ startUs: 0, endUs: 5e5 }], brightness: 0.05 }, { copy: 'never', sink: 'memory' });
      await de1.release();
      const desktopAfterExp = {
        screen: desktop.screen.worker !== undefined,
        exporter: desktop.exporter.worker !== undefined,
      };
      await dm.close();

      const media = await compact.open(await bytes('h264.mp4'));
      const afterOpen = {
        screen: compact.screen.worker !== undefined,
        player: compact.player.worker !== undefined,
        exporter: compact.exporter.worker !== undefined,
      };
      const f1 = await media.frame(5e5);
      f1?.close();
      const exp1 = await media.export({ parts: [{ startUs: 0, endUs: 5e5 }], brightness: 0.05 }, { copy: 'never', sink: 'memory' });
      await exp1.release();
      const afterExp1 = {
        screen: compact.screen.worker !== undefined,
        player: compact.player.worker !== undefined,
        exporter: compact.exporter.worker !== undefined,
        bytes1: exp1.bytes,
      };
      // Frame and 2nd export work seamlessly after idle worker termination, carrying failed/settled soundCalibration across restarts.
      const f2 = await media.frame(8e5, { edit: { look: 'cool' } });
      const f2Ok = f2 !== null && f2.width > 0;
      f2?.close();
      compact.soundCalibration['48000:2:160000'] = null;
      const exp2 = await media.export({ parts: [{ startUs: 0, endUs: 5e5 }], volume: 0.8 }, { sink: 'memory' });
      await exp2.release();
      const afterExp2 = {
        exporter: compact.exporter.worker !== undefined,
        bytes2: exp2.bytes,
        soundBy2: exp2.soundBy,
        calStillNull: compact.soundCalibration['48000:2:160000'] === null,
      };
      await media.close();
      return { desktopAfterOpen, desktopAfterExp, afterOpen, afterExp1, f2Ok, afterExp2 };
    } finally {
      desktop.close();
      compact.close();
    }
  });
  assert.deepEqual(lifecycle.desktopAfterOpen, { screen: true, player: true, exporter: true }, 'desktop must keep pre-warming player/exporter');
  assert.deepEqual(lifecycle.desktopAfterExp, { screen: true, exporter: true }, 'desktop must keep screen/exporter warm across exports');
  assert.deepEqual(lifecycle.afterOpen, { screen: true, player: false, exporter: false }, 'compact mode must spawn player and exporter lazily');
  assert.equal(lifecycle.afterExp1.screen, false, 'compact mode must stop idle screen worker during export');
  assert.equal(lifecycle.afterExp1.player, false, 'compact mode must keep idle player worker stopped');
  assert.equal(lifecycle.afterExp1.exporter, false, 'compact mode must stop idle exporter worker after export');
  assert.ok(lifecycle.afterExp1.bytes1 > 0 && lifecycle.f2Ok && lifecycle.afterExp2.bytes2 > 0);
  assert.equal(lifecycle.afterExp2.exporter, false, 'compact mode must stop exporter again after 2nd export');
  assert.equal(lifecycle.afterExp2.soundBy2, 'ffmpeg', 'seeded null soundCalibration must skip browser AAC and use FFmpeg');
  assert.equal(lifecycle.afterExp2.calStillNull, true, 'confirmed null soundCalibration must stay preserved');

  // 3. Desktop (`compact: false`) reuses Painter.light across distinct HDR frames and frees it on rest(); compact mode releases it immediately after each frame.
  const hdrLight = await runWithCard(async () => {
    const { Preview } = await import('/src/preview.js');
    const { cardFor, Painter } = await import('/src/card.js');
    const { complete } = await import('/src/edit.js');
    const stream = { width: 64, height: 36, fpsNum: 30, fpsDen: 1, sarNum: 1, sarDen: 1, rotation: 0, matrix: 1, primaries: 1, hdr: { primaries: 9, transfer: 18 } };
    const card = cardFor(stream, { draw: 'card' });
    const painter = new Painter(card);
    const edit = complete({}, 2e6);
    const size = { width: 64, height: 36, fpsNum: 30, fpsDen: 1 };
    const mkSurface = (v) => {
      const c = new OffscreenCanvas(64, 36);
      const ctx = c.getContext('2d');
      ctx.fillStyle = `rgb(${v},${v},${v})`;
      ctx.fillRect(0, 0, 64, 36);
      return Object.assign(c, { format: null, visibleRect: { x: 0, y: 0, width: 64, height: 36 }, codedWidth: 64, codedHeight: 36 });
    };
    const preview = Object.assign(new Preview(), {
      job: { rest() {}, close() {} },
      stream,
      painter,
      times: [],
      cursor: null,
      decodeForCard: async (us) => {
        painter.load(mkSurface(40 + (Math.round(us / 1000) % 180)), stream);
      },
    });
    const desktopCanvases = [];
    const compactLights = [];
    try {
      for (const us of [0, 50_000, 100_000]) {
        const pic = await preview.picture({ edit, size, shown: { number: us / 50_000, part: edit.parts[0], us }, compact: false });
        pic.close();
        desktopCanvases.push(painter.light?.canvas ?? null);
      }
      const desktopReused = desktopCanvases[0] !== null && desktopCanvases[0] === desktopCanvases[1] && desktopCanvases[1] === desktopCanvases[2];
      preview.rest();
      const clearedOnRest = painter.light === null;
      for (const us of [150_000, 200_000]) {
        const pic = await preview.picture({ edit, size, shown: { number: us / 50_000, part: edit.parts[0], us }, compact: true });
        pic.close();
        compactLights.push(painter.light);
      }
      return { desktopReused, clearedOnRest, compactReleasedEach: compactLights.every((l) => l === null) };
    } finally {
      preview.close();
    }
  });
  assert.deepEqual(hdrLight, { desktopReused: true, clearedOnRest: true, compactReleasedEach: true });
});

test('short, narrow, or scaled desktop viewports keep warm workers while mobile emulation uses compact mode', async () => {
  await browserFile();
  const cases = [
    { label: 'desktop-1280x500', width: 1280, height: 500, scale: 1, mobile: false, wantCompact: false },
    { label: 'desktop-1280x501', width: 1280, height: 501, scale: 1, mobile: false, wantCompact: false },
    { label: 'desktop-480x800', width: 480, height: 800, scale: 1, mobile: false, wantCompact: false },
    // High-DPI scaled desktop displays (e.g. 1366x768 @ 175% = 780x438, 1920x1080 @ 225% = 853x480)
    // expose CSS screen.height <= 500 while remaining desktop browsers.
    { label: 'desktop-scaled-175', width: 780, height: 438, scale: 1.75, mobile: false, screenWidth: 780, screenHeight: 438, wantCompact: false },
    { label: 'desktop-scaled-225', width: 853, height: 480, scale: 2.25, mobile: false, screenWidth: 853, screenHeight: 480, wantCompact: false },
    { label: 'mobile-412x915', width: 412, height: 915, scale: 3, mobile: true, wantCompact: true },
  ];
  try {
    for (const c of cases) {
      if (c.screenWidth) {
        await page.send('Emulation.setDeviceMetricsOverride', {
          width: c.width, height: c.height, deviceScaleFactor: c.scale, mobile: false,
          screenWidth: c.screenWidth, screenHeight: c.screenHeight,
        });
        await page.send('Emulation.setTouchEmulationEnabled', { enabled: false });
      } else {
        await page.size(c.width, c.height, c.scale, c.mobile);
      }
      const got = await page.run(async () => {
        const eng = new Engine();
        const state = () => [eng.screen.worker !== undefined, eng.player.worker !== undefined, eng.exporter.worker !== undefined];
        let media;
        try {
          media = await eng.open(await bytes('h264.mp4'));
          const afterOpen = state();
          const out = await media.export({ parts: [{ startUs: 0, endUs: 5e5 }], brightness: 0.05 }, { copy: 'never', sink: 'memory' });
          await out.release();
          return {
            compact: eng.compact,
            coarse: matchMedia('(pointer: coarse)').matches,
            screen: [screen.width, screen.height],
            inner: [innerWidth, innerHeight],
            afterOpen,
            afterExport: state(),
          };
        } finally {
          await media?.close();
          eng.close();
        }
      });
      assert.equal(got.compact, c.wantCompact, `${c.label}: ${JSON.stringify(got)}`);
      assert.deepEqual(got.afterOpen, c.wantCompact ? [true, false, false] : [true, true, true], `${c.label} afterOpen: ${JSON.stringify(got)}`);
      assert.deepEqual(got.afterExport, c.wantCompact ? [false, false, false] : [true, true, true], `${c.label} afterExport: ${JSON.stringify(got)}`);
    }
  } finally {
    await page.size(1280, 800, 1, false);
  }
});

test('desktop back-to-back thumbnails keep decoder position and frame cache while compact mode releases immediately', async () => {
  await browserFile();
  const res = await runWithCard(async () => {
    const engine = faulty({ draw: 'card' });
    const opts = { maxWidth: 180, maxHeight: 120 };
    let media;
    try {
      media = await engine.open(await bytes('h264.mp4'));
      // Warm on desktop (`compact === false`) inside the first GOP (25 fps, 40 ms per frame).
      await media.thumbnails([400_000], ({ bitmap }) => bitmap?.close(), opts);
      const beforeAdj = await engine.counts('screen');
      for (let i = 1; i <= 6; i++) {
        await media.thumbnails([400_000 + i * 40_000], ({ bitmap }) => bitmap?.close(), opts);
      }
      const afterAdj = await engine.counts('screen');
      for (let i = 0; i < 4; i++) {
        await media.thumbnails([640_000], ({ bitmap }) => bitmap?.close(), opts);
      }
      const afterSame = await engine.counts('screen');

      // In compact mode, thumbnails must still rest and close the decoder immediately when a call ends.
      engine.compact = true;
      await media.thumbnails([680_000], ({ bitmap }) => bitmap?.close(), opts);
      const afterCompact = await engine.counts('screen');
      return {
        warmSubmitted: beforeAdj.submitted,
        adjSubmitted: afterAdj.submitted - beforeAdj.submitted,
        adjDrawn: afterAdj.drawn - beforeAdj.drawn,
        adjDecoders: afterAdj.decoders,
        sameSubmitted: afterSame.submitted - afterAdj.submitted,
        sameDrawn: afterSame.drawn - afterAdj.drawn,
        compactDecoders: afterCompact.decoders,
      };
    } finally {
      await media?.close();
      engine.close();
    }
  });
  assert.ok(res.warmSubmitted > 0, `desktop thumbnails must use browser VideoDecoder: ${JSON.stringify(res)}`);
  assert.ok(res.adjSubmitted <= 12, `desktop adjacent thumbnails must continue forward without re-decoding from keyframe: ${JSON.stringify(res)}`);
  assert.ok(res.adjDrawn >= 6, `desktop adjacent thumbnails must draw all requested frames on GPU: ${JSON.stringify(res)}`);
  assert.equal(res.adjDecoders, 1, `desktop thumbnails decoder must stay warm within REST_MS: ${JSON.stringify(res)}`);
  assert.equal(res.sameSubmitted, 0, `desktop repeated same-timestamp thumbnails must reuse cached GPU frame: ${JSON.stringify(res)}`);
  assert.ok(res.sameDrawn >= 4, `desktop repeated same-timestamp thumbnails must still draw via GPU: ${JSON.stringify(res)}`);
  assert.equal(res.compactDecoders, 0, `compact mode thumbnails must still close decoder immediately on finish: ${JSON.stringify(res)}`);
});
