// Safety rules for .github/workflows (run by CI; see .github/REPOSITORY-SETTINGS.md). Fails on:
//   - a workflow without a top-level `permissions:` block (the default token could then write),
//   - any write permission other than `security-events: write` (code scanning results), or `write-all`,
//   - an action not pinned to a full 40-character commit SHA (a moved tag could run someone else's code),
//   - pull_request_target that checks out or refers to the pull request's head (untrusted code with base privileges),
//   - pull request / issue text pasted into the workflow with ${{ }} (script injection),
//   - anything that merges, approves or enables auto-merge (pull requests are only ever merged by hand).
import { readdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';

export function lintWorkflow(name, text) {
    const bad = [], lines = text.split(/\r?\n/);
    if (!/^permissions:/m.test(text)) bad.push('no top-level "permissions:" block');
    if (/write-all/.test(text)) bad.push('"write-all" permissions');
    lines.forEach((l, i) => {
        const at = `line ${i + 1}`, code = l.replace(/\s+#.*$/, '');
        const perm = code.match(/^\s*([a-z-]+):\s*write\s*$/);
        if (perm && perm[1] !== 'security-events') bad.push(`${at}: "${perm[1]}: write" is not allowed`);
        const uses = code.match(/^\s*-?\s*uses:\s*(\S+)/);
        if (uses && !uses[1].startsWith('./') && !/@[0-9a-f]{40}$/.test(uses[1])) bad.push(`${at}: ${uses[1]} is not pinned to a full commit SHA`);
        if (/\$\{\{[^}]*github\.(event\.(pull_request\.(title|body|head\.(ref|label))|issue\.(title|body)|comment\.body|review\.body|head_commit\.message|commits)|head_ref)[^}]*\}\}/.test(code))
            bad.push(`${at}: untrusted pull request / issue text inside \${{ }}`);
        if (/gh pr merge|enablePullRequestAutoMerge|--auto\b|gh pr review --approve|merge_method/.test(code)) bad.push(`${at}: workflows never merge or approve pull requests`);
    });
    if (/^\s*pull_request_target\s*:?/m.test(text)) {
        if (/head\.sha|head\.ref|github\.head_ref|refs\/pull\//.test(text)) bad.push('pull_request_target must never check out or use the pull request head');
        if (/secrets\./.test(text)) bad.push('pull_request_target must not use secrets');
        if (/uses:\s*actions\/checkout@/.test(text) && !/ref:\s*\$\{\{\s*github\.event\.pull_request\.base\.sha\s*\}\}/.test(text))
            bad.push('pull_request_target checkout must pin ref: ${{ github.event.pull_request.base.sha }}');
    }
    return bad.map(b => `${name}: ${b}`);
}

export function lintFolder(dir) {
    return readdirSync(dir).filter(f => /\.ya?ml$/.test(f)).flatMap(f => lintWorkflow(f, readFileSync(join(dir, f), 'utf8')));
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    const problems = lintFolder(process.argv[2] || '.github/workflows');
    for (const p of problems) console.error(p);
    console.log(problems.length ? `${problems.length} workflow problem(s)` : 'workflows OK');
    process.exitCode = problems.length ? 1 : 0;
}
