// Tests for the contributor check and the workflow rules: node --test .github/scripts/contributor-policy.test.mjs
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { fileURLToPath } from 'node:url';
import { readFileSync } from 'node:fs';
import { verify, GITHUB_WEB_FLOW } from './verify-contributor.mjs';
import { lintWorkflow, lintFolder } from './lint-workflows.mjs';

const OWNER = { id: 1, login: 'owner' }, ANN = { id: 2, login: 'ann' }, EVE = { id: 3, login: 'eve' };
const policy = { approved: [{ id: 1, login: 'owner' }, { id: 2, login: 'ann' }], ownerOnly: ['.github/'] };
const commit = (author, committer = author, verified = true) => ({ sha: 'abcdef1234', author, committer, commit: { verification: { verified, reason: verified ? 'valid' : 'unsigned' } } });
const run = (over = {}) => verify({ pr: { user: ANN }, commits: [commit(ANN)], files: [{ filename: 'backend/x.mjs' }], policy, ownerId: 1, ...over });

test('a known contributor with signed commits passes', () => {
    assert.deepEqual(run().problems, []);
    assert.match(run().notes.join(), /known contributor/);
    assert.ok(run({ commits: [commit(ANN, { id: GITHUB_WEB_FLOW, login: 'web-flow' })] }).ok, 'GitHub web edits are signed by GitHub');
});

test('anyone can contribute: a new contributor\'s own signed commits pass', () => {
    const r = run({ pr: { user: EVE }, commits: [commit(EVE), commit(EVE, { id: GITHUB_WEB_FLOW, login: 'web-flow' })] });
    assert.deepEqual(r.problems, []);
    assert.match(r.notes.join(), /new contributor/);
});

test('it must really be the person who opened it', () => {
    // Eve opens a pull request with commits that are someone else's.
    const mal = { id: 9, login: 'mallory' };
    assert.match(run({ pr: { user: EVE }, commits: [commit(mal)] }).problems.join(), /written by @mallory/);
    assert.match(run({ pr: { user: EVE }, commits: [commit(EVE, mal)] }).problems.join(), /committed by @mallory/);
    assert.match(run({ pr: { user: EVE }, commits: [commit(mal, { id: GITHUB_WEB_FLOW, login: 'web-flow' })] }).problems.join(), /written by @mallory/,
        'a web edit still has to be by the author');
    // An e-mail that belongs to no account, or an unsigned / unverified commit, never passes.
    assert.match(run({ pr: { user: EVE }, commits: [commit(null)] }).problems.join(), /not linked to any GitHub account/);
    assert.match(run({ pr: { user: EVE }, commits: [commit(EVE, EVE, false)] }).problems.join(), /not signed/);
    // Not even a known contributor's commits: nobody can resubmit someone else's signed work as their own.
    assert.match(run({ pr: { user: EVE }, commits: [commit(EVE), commit(ANN)] }).problems.join(), /written by @ann/);
});

test('the account is matched by ID, not by name', () => {
    // Someone who registered the old name "ann" is not Ann, and can't pass off Ann's commits as theirs.
    const fake = { id: 7, login: 'ann' };
    const r = run({ pr: { user: fake } });
    assert.equal(r.ok, false);
    assert.match(r.problems.join(), /written by @ann \(id 2\)/);
    assert.match(r.notes.join(), /new contributor/);
    const renamed = run({ pr: { user: { id: 2, login: 'ann-new' } }, commits: [commit({ id: 2, login: 'ann-new' })] });
    assert.equal(renamed.ok, true);
    assert.match(renamed.notes.join(), /old name @ann/);
});

test('new GitHub accounts are pointed out, not refused', () => {
    const now = Date.parse('2026-12-17T00:00:00Z');
    const young = run({ pr: { user: EVE }, commits: [commit(EVE)], account: { created_at: '2026-12-10T00:00:00Z' }, now });
    assert.equal(young.ok, true);
    assert.match(young.notes.join(), /7 day\(s\) old/);
    assert.doesNotMatch(run({ account: { created_at: '2020-01-01T00:00:00Z' }, now }).notes.join(), /day\(s\) old/);
});

test('every commit is checked; an empty pull request fails', () => {
    assert.match(run({ commits: [commit(ANN), commit(EVE)] }).problems.join(), /written by @eve/);
    assert.match(run({ commits: [commit(ANN, EVE)] }).problems.join(), /committed by @eve/);
    assert.equal(run({ commits: [] }).ok, false);
});

test('owner-only files: workflows, CODEOWNERS and the list itself', () => {
    const r = run({ files: [{ filename: '.github/contributors.json' }] });
    assert.match(r.problems.join(), /Only the repository owner/);
    assert.match(run({ files: [{ filename: 'x.yml', previous_filename: '.github/workflows/test.yml' }] }).problems.join(), /Only the repository owner/, 'a rename out counts');
    assert.ok(run({ pr: { user: OWNER }, commits: [commit(OWNER)], files: [{ filename: '.github/workflows/test.yml' }] }).ok);
});

test('workflow rules', () => {
    const ok = 'on: pull_request\npermissions:\n  contents: read\njobs:\n  a:\n    steps:\n      - uses: actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7\n';
    assert.deepEqual(lintWorkflow('ok', ok), []);
    assert.match(lintWorkflow('w', ok.replace('permissions:\n  contents: read\n', '')).join(), /no top-level/);
    assert.match(lintWorkflow('w', ok.replace('contents: read', 'contents: write')).join(), /contents: write/);
    assert.match(lintWorkflow('w', ok.replace(/@[0-9a-f]{40}/, '@v7')).join(), /not pinned/);
    assert.match(lintWorkflow('w', ok + '      - run: echo "${{ github.event.pull_request.title }}"\n').join(), /untrusted/);
    assert.match(lintWorkflow('w', ok + '      - run: gh pr merge 1 --auto\n').join(), /never merge/);
    const target = ok.replace('on: pull_request', 'on:\n  pull_request_target:');
    assert.match(lintWorkflow('t', target).join(), /base\.sha/);
    assert.match(lintWorkflow('t', target + '        with: { ref: "${{ github.event.pull_request.head.sha }}" }\n').join(), /never check out/);
    assert.deepEqual(lintWorkflow('t', target + '        with:\n          ref: ${{ github.event.pull_request.base.sha }}\n'), []);
});

test('this repository: workflows pass, the list is well-formed', () => {
    assert.deepEqual(lintFolder(fileURLToPath(new URL('../workflows', import.meta.url))), []);
    const list = JSON.parse(readFileSync(new URL('../contributors.json', import.meta.url), 'utf8'));
    assert.ok(list.approved.length >= 1);
    for (const c of list.approved) assert.ok(Number.isInteger(c.id) && c.id > 0 && typeof c.login === 'string', JSON.stringify(c));
    assert.equal(new Set(list.approved.map(c => c.id)).size, list.approved.length, 'no duplicate IDs');
    assert.ok(list.ownerOnly.includes('.github/'));
});
