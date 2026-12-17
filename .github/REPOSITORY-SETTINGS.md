# Repository settings (set by hand on GitHub)

The files in this repository (workflows, `CODEOWNERS`, `contributors.json`) only protect anything once these settings
are on. GitHub doesn't read them from files, so the owner sets them in the repository's **Settings**. Nothing here
affects people who download, build or self-host the project: it only controls what can be merged.

Check them again after any change to the repository's visibility or owner.

## 1. Ruleset for the default branch

**Settings → Rules → Rulesets → New ruleset → Import a ruleset**, and choose
[`.github/rulesets/protect-default-branch.json`](rulesets/protect-default-branch.json). It sets everything below.
To set it up by hand instead, create a **branch ruleset**, set **Enforcement status: Active**, and under
**Target branches** add **Include default branch**. Then:

| Setting | Value | Why |
|---|---|---|
| Bypass list | **Repository admin** (always) only | The owner can push fixes directly and merge their own pull requests. Nobody else bypasses. |
| Restrict deletions | on | The branch can't be deleted. |
| Block force pushes | on | History can't be rewritten. |
| Require signed commits | on | Every commit on the branch carries a signature GitHub verified. |
| Require a pull request before merging | on | |
| ↳ Required approvals | **1** | Only people with write access count, so in practice: the owner. |
| ↳ Dismiss stale pull request approvals when new commits are pushed | **on** | An approval covers exactly the code that was reviewed. |
| ↳ Require review from Code Owners | **on** | Paths in `.github/CODEOWNERS` (backend, launcher, native DLLs, installers, dependencies, workflows) need the owner. |
| ↳ Require approval of the most recent reviewable push | **on** | Someone can't push after the approval and merge. |
| ↳ Require conversation resolution before merging | on | |
| ↳ Allowed merge methods | Squash, Merge | GitHub signs the merge commit. |
| Require status checks to pass | on, with **Require branches to be up to date before merging** | The required checks are listed in the ruleset file (they're the job names in `.github/workflows/`). |
| Require code scanning results | **CodeQL**: security alerts *High or higher*, alerts *Errors* | A pull request that adds a serious CodeQL finding can't be merged. |

A status check only appears in the picker after it has run once. Import the ruleset (or add the checks) after the
first pull request has run the workflows.

## 2. Pull requests

**Settings → General → Pull Requests**

- **Allow auto-merge: off.** Pull requests are only ever merged by hand, by the owner.
- Allow squash merging and merge commits (GitHub signs both). Turn rebase merging off: rebased commits can lose
  their verified signature, and the ruleset requires one.
- Always suggest updating pull request branches: on.

## 3. Actions

**Settings → Actions → General**

- **Actions permissions:** *Allow techwhipped, and select non-techwhipped, actions and reusable workflows* → tick
  **Allow actions created by GitHub**. Also tick **Require actions to be pinned to a full-length commit SHA**.
  (`lint-workflows.mjs` checks the pins too.)
- **Approval for running fork pull request workflows from contributors:** *Require approval for all external
  contributors*. The owner looks at a stranger's pull request before any workflow runs its code.
- **Workflow permissions:** *Read repository contents and packages permissions*, and **Allow GitHub Actions to create
  and approve pull requests: off.**
- Fork pull request workflows in a public repository never get secrets or a write token from GitHub. This repository
  has **no Actions secrets**, and none are needed. Keep it that way: release signing and publishing happen on the
  owner's PC, never in a workflow.

`contributor-check.yml` uses `pull_request_target` so it can check pull requests from forks. It is safe because it
checks out only the base branch's `.github/` folder, runs only that script, has a read-only token and uses no
secrets. `lint-workflows.mjs` fails CI if any workflow breaks those rules.

## 4. Code security

**Settings → Code security**

- **Dependency graph:** on (dependency review needs it).
- **Dependabot alerts:** on. **Dependabot security updates:** on. Its pull requests are reviewed and merged by hand
  like any other.
- **Code scanning → CodeQL analysis:** leave *Default setup* **off**: `security.yml` is the CodeQL setup (both can't run).
- **Secret scanning:** on. **Push protection:** on.
- **Private vulnerability reporting:** on. `SECURITY.md` sends reporters there.

## 5. People

**Settings → Collaborators and teams:** contributors are **not** given write access. They work from forks and open
pull requests. Anyone may contribute; nobody needs to be added anywhere first. Turn on two-factor authentication for the owner account, and add a signing key (CONTRIBUTING.md,
"Signing your commits").

## Known contributors (owner, optional)

Contributors don't need approval: the **Contributor verified** check proves every commit is signed and made by the
account that opened the pull request, and you review and merge by hand. To have the check mark someone as a known
contributor (for example after their first merged change):

1. Get their account ID: `gh api users/<login> --jq .id`. Check it's the person you mean: same profile, same
   Discord contact.
2. Add `{ "id": <id>, "login": "<login>", "approved": "<date>" }` to `approved` in `.github/contributors.json` and
   commit it to the default branch.

Reviewing a pull request from someone new: the check says so, and says when their GitHub account is under 30 days old.
Actions also waits for your approval before running any workflow on a stranger's code (section 3).
