#!/usr/bin/env node
// Proposes a decision's `governs:` list from the files changed alongside it (ADR-0030
// decision 3).
//
//   node scripts/seed-governs.mjs --staged         (a new decision: what this commit stages)
//   node scripts/seed-governs.mjs adr/NNNN-x.md    (backfill: the commit that added the record)
//
// Prints a `governs:` block ready to paste into the record's frontmatter, and on stderr each
// changed file it left out and why. A proposal, never a verdict: the author widens it to
// globs or trims it, and the seed's known blind spot is a consumer written after the deciding
// commit in a file that commit never touched, which only a widened glob covers. A record
// committed before any of its code is that blind spot whole: its seed is empty, as ADR-0027's
// and ADR-0030's were at backfill, so their lists were written by hand.

import { execFileSync } from 'node:child_process';
import { realpathSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

import { PATTERN_CHARS, trackedNames } from './check-governs.mjs';

/** The method's own documents: the records, the generated index inside `adr/`, and the
 *  ledger (ADR-0010). A decision governing them would deliver itself to every record edit. */
const METHOD_DOCUMENTS = [/^adr\//, /^slices\//, /^LEDGER\.md$/];

/** `git --numstat` writes `-` for both counts when it treats a file as binary. */
const BINARY_COUNT = '-';

/** Added, copied and modified only, with renames split into a delete and an add: a deleted
 *  path can only seed a dead glob, which `check-governs` would then fail the commit on. */
const CHANGE_ARGS = ['--numstat', '-z', '--no-renames', '--diff-filter=ACM'];

/** A path written bare in the YAML block; anything else is quoted so it parses back as
 *  itself. */
const PLAIN_PATH = /^[A-Za-z0-9._/-]+$/;

const git = (cwd, args) => execFileSync('git', args, { cwd, encoding: 'utf8', maxBuffer: 256 * 1024 * 1024 });

/** `<added>\t<deleted>\t<path>\0` records, as `--numstat -z` writes them without renames. */
function parseNumstat(output) {
  return output.split('\0').filter(Boolean).map((record) => {
    const [added, deleted, path] = record.split('\t');
    return { path, binary: added === BINARY_COUNT && deleted === BINARY_COUNT };
  });
}

/**
 * Splits changed files into the seed and the rest, each with the reason it was left out.
 *
 * @param {{path: string, binary: boolean}[]} changes
 * @param {Set<string> | null} tracked names that still exist, or null when every change does
 *   (a staged file is in the index by definition)
 * @returns {{governs: string[], omitted: {path: string, reason: string}[]}}
 */
export function seedFrom(changes, tracked) {
  const governs = [];
  const omitted = [];
  for (const { path, binary } of changes) {
    const reason = omissionReason(path, binary, tracked);
    if (reason) omitted.push({ path, reason });
    else governs.push(path);
  }
  return { governs: governs.sort(), omitted };
}

function omissionReason(path, binary, tracked) {
  if (METHOD_DOCUMENTS.some((pattern) => pattern.test(path))) return 'a method document';
  if (binary) return 'binary';
  if (tracked && !tracked.has(path)) return 'no longer tracked';
  // A name holding pattern characters would be read as a glob and match something else, or
  // fail R16; one that needs them is written as a glob by hand.
  if (PATTERN_CHARS.test(path) || path.includes(',')) return 'holds glob characters';
  return null;
}

/** The seed for a decision being committed now: the staged changes. */
export function seedStaged(cwd = process.cwd()) {
  return seedFrom(parseNumstat(git(cwd, ['diff', '--cached', ...CHANGE_ARGS])), null);
}

/** The seed for a decision already committed: the changes in the commit that added it,
 *  minus anything since deleted. */
export function seedCommitted(recordPath, cwd = process.cwd()) {
  // --reverse: a record deleted and re-added has several adding commits; the first decided.
  // `:(top)` reads the record path from the repo root, as every path here is, from any cwd.
  const adding = git(cwd, ['log', '--reverse', '--diff-filter=A', '--format=%H', '--', `:(top)${recordPath}`])
    .split('\n').filter(Boolean);
  if (adding.length === 0) throw new Error(`no commit adds ${recordPath}; is it committed under that path?`);
  const changes = parseNumstat(git(cwd, ['diff-tree', '--root', '-r', '--no-commit-id', ...CHANGE_ARGS, adding[0]]));
  return seedFrom(changes, new Set(trackedNames('HEAD', cwd)));
}

function governsBlock(paths) {
  if (paths.length === 0) return 'governs: []';
  const items = paths.map((p) => `  - ${PLAIN_PATH.test(p) ? p : JSON.stringify(p)}`);
  return ['governs:', ...items].join('\n');
}

function main(argv) {
  const [target] = argv;
  if (!target) {
    console.error('usage: seed-governs.mjs --staged | <adr/NNNN-record.md>');
    return 2;
  }
  const { governs, omitted } = target === '--staged' ? seedStaged() : seedCommitted(target);
  console.log(governsBlock(governs));
  for (const { path, reason } of omitted) console.error(`  omitted  ${path} (${reason})`);
  return 0;
}

// realpath on both sides: through a symlink a raw argv compare is false and main() silently
// never runs (ADR-0015).
if (process.argv[1] && realpathSync(process.argv[1]) === fileURLToPath(import.meta.url)) {
  process.exit(main(process.argv.slice(2)));
}
