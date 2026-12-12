#!/usr/bin/env node
// Checks that every glob an in-force decision governs still matches a file (ADR-0030).
//
//   node scripts/check-governs.mjs [tree-ish]      (default: the index, as `git write-tree`)
//
// Fails when an `accepted` or `amended` record carries a `governs` glob that matches no
// tracked name in the tree. A dead glob is a delivery that stopped without a sound: the
// decision is never handed to the edit it governs, and nothing says so. No dead glob has
// happened yet; the check rests on that failure class, the same one that left R14/R15
// reporting green for a release while opening no file (ADR-0021).
//
// A sibling of `check-immutable.mjs`, not a lint rule, because whether a glob matches is
// decided by the names in a tree, and `lint(root)` sees one directory that the hook fills
// with `READ_SCOPE` alone, where every source file is absent (ADR-0030 decision 4). Both
// the records and the names are read from the tree, never from disk, so there is no
// working-tree mode for a run to disagree with the hook through.

import { execFileSync } from 'node:child_process';
import { realpathSync } from 'node:fs';
import { posix } from 'node:path';
import { fileURLToPath } from 'node:url';

import { inForceGovernance, parseFrontmatter } from './lint-docs.mjs';

/** Only adr/ is read: a slice may not carry `governs` (R16), so the slices would be
 *  parsed to be thrown away. The generated index is not a record (ADR-0010). */
const RECORD_DIR = 'adr';
const GENERATED = 'INDEX.md';

const git = (cwd, args, input) => execFileSync('git', args, {
  cwd, input, maxBuffer: 256 * 1024 * 1024,
});

/** Every tracked name in `tree`, root-relative with `/` separators as git writes them.
 *  `--full-tree` because without it git lists names relative to cwd, and a run from a
 *  subdirectory then finds no records and passes in silence. */
export function trackedNames(tree, cwd) {
  return git(cwd, ['ls-tree', '-r', '--full-tree', '--name-only', '-z', tree]).toString('utf8').split('\0').filter(Boolean);
}

/**
 * The records in `tree`, shaped as `loadDocs` shapes them so the linter's own predicate
 * decides what is in force.
 *
 * One `git cat-file --batch` for all of them rather than a `git show` each: a process per
 * record is about 2 ms, and on boxel's 320 that is most of a second added to every commit,
 * which is how a hook gets deleted (ADR-0018). The batch output is a header line, then
 * exactly <size> bytes, then a newline, so it is split by byte count, never by searching
 * for a delimiter that record text could contain.
 */
function recordsIn(tree, cwd, names) {
  const paths = names.filter((p) => p.startsWith(`${RECORD_DIR}/`) && p.endsWith('.md')
    && !p.endsWith(`/${GENERATED}`));
  if (paths.length === 0) return [];

  const out = git(cwd, ['cat-file', '--batch'], paths.map((p) => `${tree}:${p}\n`).join(''));
  const docs = [];
  let at = 0;
  for (const path of paths) {
    const headerEnd = out.indexOf(0x0a, at);
    const header = out.subarray(at, headerEnd).toString('utf8');
    if (!/ blob \d+$/.test(header)) throw new Error(`git cat-file could not read ${tree}:${path} (${header})`);
    const size = Number(header.split(' ')[2]);
    const text = out.subarray(headerEnd + 1, headerEnd + 1 + size).toString('utf8');
    docs.push({ path, file: posix.basename(path), kind: RECORD_DIR, ...parseFrontmatter(text) });
    at = headerEnd + 1 + size + 1;
  }
  return docs;
}

/** Characters that make a glob segment a pattern rather than a literal directory name. */
export const PATTERN_CHARS = /[*?[\]{}()!+@]/;

/**
 * The directory prefix every name matching `glob` must start with: its leading segments up
 * to the first that holds a pattern character, normalised so `src//a.ts`, which the matcher
 * accepts for `src/a.ts`, is not filtered away.
 *
 * A filter only, never a verdict: `matchesGlob` still decides each candidate. It exists
 * because the matcher recompiles its pattern on every call, so a dead glob, which by
 * definition is tried against every name, cost 4.1 s for 100 dead globs over 10,000 names
 * (measured 2026-12-10), and the failing commit is exactly the one that pays it.
 */
function literalPrefix(glob) {
  const directories = glob.split('/').slice(0, -1);
  const literal = [];
  for (const segment of directories) {
    if (PATTERN_CHARS.test(segment)) break;
    literal.push(segment);
  }
  // normalize keeps a trailing slash (`src//` stays `src/`), so it is stripped before the
  // one separator is added back; `.` alone is the root, where every name is a candidate.
  const directory = posix.normalize(literal.join('/')).replace(/\/+$/, '');
  return directory === '' || directory === '.' ? '' : `${directory}/`;
}

/**
 * @returns {string[]} one message per dead glob; empty means every in-force glob matches.
 */
export function checkGoverns(tree, cwd = process.cwd()) {
  const names = trackedNames(tree, cwd);
  const problems = [];
  for (const { doc, globs } of inForceGovernance(recordsIn(tree, cwd, names))) {
    for (const glob of globs) {
      const prefix = literalPrefix(glob);
      const matches = (name) => name.startsWith(prefix) && posix.matchesGlob(name, glob);
      if (!names.some(matches)) {
        problems.push(`${doc.path}: governs "${glob}" matches no tracked file`);
      }
    }
  }
  return problems;
}

/** The default is the index, so the pre-commit framework can call this with no arguments:
 *  its `entry` is argv, never a shell. The hook still names the tree it wrote, and CI
 *  names `HEAD` (ADR-0018). */
function main(argv) {
  const tree = argv[0] ?? git(process.cwd(), ['write-tree']).toString('utf8').trim();
  const problems = checkGoverns(tree);
  for (const problem of problems) console.error(`  GOVERNS  ${problem}`);
  if (problems.length) {
    console.error(
      `\n${problems.length} governs glob(s) match nothing, so the decision is never delivered to\n`
      + 'the files it was meant for. Point the glob at where those files live now, or, if the\n'
      + 'decision no longer applies, supersede it (ADR-0030).',
    );
    return 1;
  }
  return 0;
}

// realpath on both sides: through a symlink a raw argv compare is false and main() silently
// never runs (ADR-0015).
if (process.argv[1] && realpathSync(process.argv[1]) === fileURLToPath(import.meta.url)) {
  process.exit(main(process.argv.slice(2)));
}
