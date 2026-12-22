'use strict';
// A single fixed compiler per child. All imports must be present in standard JSON.
const compilers = {
  '0.8.26': 'solc-26',
  '0.8.28': 'solc-28',
  '0.8.29': 'solc-29',
  '0.8.30': 'solc-30',
};
const name = compilers[process.argv[2]];
if (!name) process.exit(1);
const solc = require(name);
if (!solc.version().startsWith(process.argv[2] + '+')) process.exit(1);
const input = require('node:fs').readFileSync(0, 'utf8');
process.stdout.write(solc.compile(input));
