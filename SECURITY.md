# Security policy

The code in this repository (the launchers, `Client.dll`, the game-server kit) is also used by the official rVclient
service, where real players play. A security problem in it can let someone cheat, get around a ban, take over an
account or take a server down, so please report it privately and give us the chance to fix it first.

## Please don't

- open a public GitHub issue or pull request about it,
- post it in a Discord channel, on social media or in a video,
- test it against other players' accounts or against the official service, or keep using it after you've confirmed it works,
- run denial-of-service tests against anyone's servers.

## How to report

1. **Preferred: GitHub's private reporting.** Open the **Security** tab of this repository and choose
   **Report a vulnerability**. Only the maintainers can see it.
2. **Or:** contact a team member **by direct message** on our Discord ([discord.gg/rvclient](https://discord.gg/rvclient))
   and say you have a security report. We'll move it somewhere private.

Include what the problem is, the steps to reproduce it on a setup of your own, which part it affects (launcher,
`Client.dll`, game-server kit, setup scripts), the version or commit, and whether you think anyone has used it.

## How this repository protects its code

- **Merging needs a verified contributor.** Anyone can open a pull request, but it can only be merged when its author
  is on the approved list (by GitHub account ID, not username), every commit carries a signature GitHub verified,
  and every commit was written by an approved account. The **Contributor verified** check tests this on every pull
  request. Details: [CONTRIBUTING.md](CONTRIBUTING.md#contributor-verification).
- **The owner approves sensitive changes:** reference backend, conformance kit, launcher, native DLLs, server kit,
  installers, dependencies, tests and workflows ([CODEOWNERS](.github/CODEOWNERS)). A new push cancels earlier approvals.
- **Checks before merging:** tests and builds, CodeQL code scanning and dependency review must pass.
- **Pull requests can't reach secrets or write access.** Workflows run with a read-only token, actions are pinned to
  exact commits, and the repository holds no Actions secrets. The contributor check never runs a pull request's
  code. Releases are built and published by the owner, never by a workflow.
- **Nothing is merged automatically.**

The settings behind this are listed in [.github/REPOSITORY-SETTINGS.md](.github/REPOSITORY-SETTINGS.md). None of it
affects downloading, building or hosting the project.

## Self-hosted backends

Each self-hosted backend belongs to the people who run it. Problems in **your own** backend are yours to fix; we
can't support or audit third-party backends. If you find a problem in the guide or the conformance kit that would
lead people to build something unsafe, report that to us here.

## What happens next

- We'll confirm we got your report, usually within a few days, and keep you updated while we fix it.
- Fixes reach the official service first; details become public only after that.
- With your permission, we'll credit you in the release notes for the fix.

## Supported versions

Only the latest release and the current `main` branch get security fixes.
