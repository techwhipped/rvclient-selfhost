// Contributor check for pull requests (see CONTRIBUTING.md, "Contributor verification").
//
// Runs from the BASE branch (workflow contributor-check.yml, pull_request_target): the pull request's own code is never
// checked out or run, so a pull request can't change the rules it is checked against. Read-only token, no secrets.
//
// A pull request passes when:
//   1. anyone may open one and have it merged after the owner's review - no approval list is needed. Accounts on
//      .github/contributors.json (matched by GitHub user ID, which never changes) are shown as known contributors;
//   2. every commit carries a signature GitHub verified (the "Verified" badge): signed with a key on the committer's
//      own GitHub account;
//   3. it really is the person who opened the pull request: every commit was WRITTEN by that account (the commit
//      e-mail is linked to it) and COMMITTED by it or by GitHub itself (web edits / "Update branch", which GitHub
//      signs for the signed-in user). Anything else - someone else's commits (a known contributor's too), an e-mail
//      linked to no account - fails;
//   4. files under an owner-only path (.github/ - workflows, CODEOWNERS, this list) are changed by the owner only.
// A new GitHub account (under NEW_ACCOUNT_DAYS old) is pointed out to the owner, it doesn't fail the check.
// Passing this check never merges anything: the owner still reviews and merges by hand.
import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';

export const GITHUB_WEB_FLOW = 19864447;   // GitHub's own committer account for web edits and "Update branch"
export const NEW_ACCOUNT_DAYS = 30;

export function verify({ pr, commits, files, policy, ownerId, account = null, now = Date.now() }) {
    const known = new Map((policy.approved || []).map(c => [Number(c.id), c]));
    const problems = [], notes = [];
    const who = u => u ? `@${u.login} (id ${u.id})` : 'an e-mail not linked to any GitHub account';

    const author = pr.user;
    const authorId = Number(author?.id);
    if (!author || !Number.isInteger(authorId) || authorId <= 0) problems.push('The pull request has no author account.');
    else if (known.has(authorId)) {
        const k = known.get(authorId);
        notes.push(`@${author.login} is a known contributor.`);
        if (k.login && k.login.toLowerCase() !== author.login.toLowerCase())
            notes.push(`@${author.login} is listed under the old name @${k.login} (same account ID).`);
    } else notes.push(`@${author.login} is a new contributor: welcome. The owner reviews every change before it is merged.`);
    if (account?.created_at) {
        const days = Math.floor((now - Date.parse(account.created_at)) / 86_400_000);
        if (Number.isFinite(days) && days < NEW_ACCOUNT_DAYS) notes.push(`The GitHub account @${author.login} is ${days} day(s) old.`);
    }

    // Every commit must be the pull request author's own - not even a known contributor's: that would let anyone
    // resubmit someone else's old signed commits as their own pull request.
    const mine = u => !!u && Number(u.id) === authorId;
    if (!commits.length) problems.push('The pull request has no commits.');
    if (commits.length >= 250) problems.push('More than 250 commits: GitHub only lists 250, so the rest cannot be checked. Squash them.');
    for (const c of commits) {
        const sha = String(c.sha || '').slice(0, 7), v = c.commit?.verification || {};
        if (!v.verified) problems.push(`Commit ${sha} is not signed with a verified signature (${v.reason || 'unknown'}). See CONTRIBUTING.md, "Signing your commits".`);
        if (!mine(c.author)) problems.push(`Commit ${sha} was written by ${who(c.author)}, not by @${author?.login ?? '?'} who opened this pull request. Commit with an e-mail on your own GitHub account.`);
        const committer = c.committer;
        if (!mine(committer) && Number(committer?.id) !== GITHUB_WEB_FLOW)
            problems.push(`Commit ${sha} was committed by ${who(committer)}, not by @${author?.login ?? '?'} who opened this pull request.`);
    }

    const ownerOnly = (policy.ownerOnly || []).map(String);
    const touched = files.map(f => f.filename).concat(files.map(f => f.previous_filename).filter(Boolean));
    const locked = [...new Set(touched.filter(name => ownerOnly.some(p => p.endsWith('/') ? name.startsWith(p) : name === p)))];
    if (locked.length && authorId !== Number(ownerId))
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
    const account = await api(`users/${encodeURIComponent(pr.user.login)}`).catch(() => null);
    const result = verify({ pr, commits, files, policy, ownerId: info.owner?.id, account });
    const lines = [`## Contributor check: ${result.ok ? 'passed' : 'not passed'}`, '',
        ...result.problems.map(p => `- ❌ ${p}`), ...result.notes.map(n => `- ℹ️ ${n}`),
        ...(result.ok ? [`- ✅ All ${commits.length} commit(s) are signed, verified and made by @${pr.user.login}.`, '',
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
