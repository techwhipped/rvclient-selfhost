// Contributor check for pull requests (see CONTRIBUTING.md, "Contributor verification").
//
// Runs from the BASE branch (workflow contributor-check.yml, pull_request_target): the pull request's own code is never
// checked out or run, so a pull request can't change the rules it is checked against. Read-only token, no secrets.
//
// A pull request passes when:
//   1. its author is on the approved list (.github/contributors.json), matched by GitHub user ID - IDs never change,
//      usernames can be renamed or re-registered by someone else;
//   2. every commit carries a signature GitHub verified (the "Verified" badge);
//   3. every commit's author is an approved GitHub account (the commit e-mail is linked to that account), and the
//      committer is an approved account or GitHub itself (web edits / "Update branch", which GitHub signs);
//   4. files under an owner-only path (.github/ - workflows, CODEOWNERS, this list) are changed by the owner only.
// Passing this check never merges anything: the owner still reviews and merges by hand.
import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';

export const GITHUB_WEB_FLOW = 19864447;   // GitHub's own committer account for web edits and "Update branch"

export function verify({ pr, commits, files, policy, ownerId }) {
    const approved = new Map((policy.approved || []).map(c => [Number(c.id), c]));
    const problems = [], notes = [];
    const who = u => u ? `@${u.login} (id ${u.id})` : 'an e-mail not linked to any GitHub account';

    const author = pr.user;
    if (!author || !approved.has(Number(author.id))) {
        problems.push(`The author ${who(author)} is not an approved contributor yet. Anyone can open a pull request; ` +
            'merging needs approval first - see CONTRIBUTING.md, "Contributor verification".');
    } else if (approved.get(Number(author.id)).login && approved.get(Number(author.id)).login.toLowerCase() !== author.login.toLowerCase()) {
        notes.push(`@${author.login} is approved under the old name @${approved.get(Number(author.id)).login} (same account ID).`);
    }

    if (!commits.length) problems.push('The pull request has no commits.');
    if (commits.length >= 250) problems.push('More than 250 commits: GitHub only lists 250, so the rest cannot be checked. Squash them.');
    for (const c of commits) {
        const sha = String(c.sha || '').slice(0, 7), v = c.commit?.verification || {};
        if (!v.verified) problems.push(`Commit ${sha} is not signed with a verified signature (${v.reason || 'unknown'}). See CONTRIBUTING.md, "Signing your commits".`);
        if (!c.author || !approved.has(Number(c.author.id))) problems.push(`Commit ${sha} was written by ${who(c.author)}, not an approved contributor.`);
        const committer = c.committer;
        if (!committer || (!approved.has(Number(committer.id)) && Number(committer.id) !== GITHUB_WEB_FLOW))
            problems.push(`Commit ${sha} was committed by ${who(committer)}, not an approved contributor.`);
    }

    const ownerOnly = (policy.ownerOnly || []).map(String);
    const touched = files.map(f => f.filename).concat(files.map(f => f.previous_filename).filter(Boolean));
    const locked = [...new Set(touched.filter(name => ownerOnly.some(p => p.endsWith('/') ? name.startsWith(p) : name === p)))];
    if (locked.length && Number(author?.id) !== Number(ownerId))
        problems.push(`Only the repository owner changes these files: ${locked.join(', ')}. Please open an issue instead.`);
    else if (locked.length) notes.push(`Owner-only files changed: ${locked.join(', ')}.`);

    return { ok: problems.length === 0, problems, notes };
}

async function api(path) {
    const out = [];
    for (let page = 1; page <= 30; page++) {
        const sep = path.includes('?') ? '&' : '?';
        const r = await fetch(`https://api.github.com/${path}${sep}per_page=100&page=${page}`, {
            headers: { authorization: `Bearer ${process.env.GH_TOKEN}`, accept: 'application/vnd.github+json', 'x-github-api-version': '2022-11-28' } });
        if (!r.ok) throw new Error(`GitHub API ${path}: HTTP ${r.status}`);
        const body = await r.json();
        if (!Array.isArray(body)) return body;
        out.push(...body);
        if (body.length < 100) break;
    }
    return out;
}

async function main() {
    const repo = process.env.REPO, number = Number(process.env.PR);
    if (!/^[\w.-]+\/[\w.-]+$/.test(repo || '') || !Number.isInteger(number) || number <= 0) throw new Error('REPO and PR must be set');
    const policy = JSON.parse(readFileSync(new URL('../contributors.json', import.meta.url), 'utf8'));
    const [pr, commits, files, info] = await Promise.all([api(`repos/${repo}/pulls/${number}`), api(`repos/${repo}/pulls/${number}/commits`),
        api(`repos/${repo}/pulls/${number}/files`), api(`repos/${repo}`)]);
    const result = verify({ pr, commits, files, policy, ownerId: info.owner?.id });
    const lines = [`## Contributor check: ${result.ok ? 'passed' : 'not passed'}`, '',
        ...result.problems.map(p => `- ❌ ${p}`), ...result.notes.map(n => `- ℹ️ ${n}`),
        ...(result.ok ? [`- ✅ @${pr.user.login} is approved and all ${commits.length} commit(s) are signed and verified.`, '',
            'This check does not merge anything: the owner reviews and merges by hand.'] : [])];
    console.log(lines.join('\n'));
    if (process.env.GITHUB_STEP_SUMMARY) {
        const { appendFileSync } = await import('node:fs');
        appendFileSync(process.env.GITHUB_STEP_SUMMARY, lines.join('\n') + '\n');
    }
    process.exitCode = result.ok ? 0 : 1;
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href)
    main().catch(e => { console.error(String(e?.message || e)); process.exitCode = 1; });
