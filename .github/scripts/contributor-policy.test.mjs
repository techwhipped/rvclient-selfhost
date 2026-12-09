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

test('an approved contributor with signed commits passes', () => {
    assert.deepEqual(run().problems, []);
    assert.ok(run({ commits: [commit(ANN, { id: GITHUB_WEB_FLOW, login: 'web-flow' })] }).ok, 'GitHub web edits are signed by GitHub');
});

test('unknown authors can open pull requests but do not pass', () => {
    const r = run({ pr: { user: EVE }, commits: [commit(EVE)] });
    assert.equal(r.ok, false);
    assert.match(r.problems.join('\n'), /not an approved contributor yet/);
});

test('approval follows the account ID, not the name', () => {
    assert.equal(run({ pr: { user: { id: 3, login: 'ann' } }, commits: [commit({ id: 3, login: 'ann' })] }).ok, false, 'someone who took the name');
    const renamed = run({ pr: { user: { id: 2, login: 'ann-new' } }, commits: [commit({ id: 2, login: 'ann-new' })] });
    assert.equal(renamed.ok, true);
    assert.match(renamed.notes.join(), /old name @ann/);
});

test('every commit must be signed, written and committed by approved accounts', () => {
    assert.match(run({ commits: [commit(ANN, ANN, false)] }).problems.join(), /not signed/);
    assert.match(run({ commits: [commit(ANN), commit(EVE)] }).problems.join(), /written by @eve/);
    assert.match(run({ commits: [commit(null)] }).problems.join(), /not linked to any GitHub account/);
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
