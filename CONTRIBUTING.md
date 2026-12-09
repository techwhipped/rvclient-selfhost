# Contributing

Thanks for helping. Anyone can open an issue or a pull request. Downloading, building and self-hosting the project
need no account and no approval. The rules below only decide what can be **merged** into this repository.

## Contributor verification

The code here is also used by the official rVclient service, where real players play, so merged code has to come
from people we know and from commits that can't be forged. A pull request can be merged when:

1. **You are an approved contributor.** Approval is tied to your GitHub **account ID** (a number that never changes),
   not your username: renaming your account keeps your approval, and someone who takes over an old username gets
   nothing. The list is [`.github/contributors.json`](.github/contributors.json), and only the owner edits it.
2. **Every commit is signed and shows "Verified" on GitHub** (see [Signing your commits](#signing-your-commits)).
3. **Every commit was written by an approved account.** The e-mail in the commit must belong to your GitHub account
   (or be your `@users.noreply.github.com` address).
4. **The checks pass:** the contributor check, the tests and builds, CodeQL code scanning and dependency review.
5. **The owner approved the pull request.** Changes to the backend, conformance kit, launcher, native DLLs
   (`RVGameClient/`, `RVServer/`, `RVLoader/` and the tools), server kit, box agent, installers and setup scripts,
   dependencies, tests and `.github/` always need the owner ([`.github/CODEOWNERS`](.github/CODEOWNERS)). A push after an approval cancels it, and the new code is reviewed again.

The **Contributor verified** check tests points 1 to 3 automatically on every pull request. Until you're approved it
shows as failed: that's expected, and your pull request stays open and can still be reviewed.

Nothing is merged automatically, ever: the owner merges by hand.

### How to get approved

Open an issue titled **Contributor verification** with:

- what you'd like to work on (or link your pull request),
- how we know you (for example your Discord name in the community),
- confirmation that you have commit signing set up.

The owner adds your account ID to the list, then re-runs the check on your pull request. Approval can be withdrawn
(for example for unreviewed AI output, secrets in commits, or code that doesn't do what it says).

### Only the owner changes

Everything under `.github/` (workflows, `CODEOWNERS`, the contributor list, the checks) is changed by the owner only.
A pull request from anyone else that touches it fails the contributor check. If something there needs changing,
open an issue.

## Signing your commits

GitHub must be able to verify the signature. The simplest way is an SSH key (Git 2.34 or newer):

```sh
ssh-keygen -t ed25519 -C "github signing"            # or use the SSH key you already have
git config --global gpg.format ssh
git config --global user.signingkey ~/.ssh/id_ed25519.pub
git config --global commit.gpgsign true
```

Then add the **public** key on GitHub: **Settings → SSH and GPG keys → New SSH key → Key type: Signing Key**. Also
check that your commit e-mail (`git config user.email`) is one of your verified GitHub e-mails or your noreply
address. GPG and S/MIME signatures work too: see GitHub's
[commit signature verification](https://docs.github.com/en/authentication/managing-commit-signature-verification).

Already made unsigned commits? Sign them again and force-push your branch:

```sh
git rebase --exec "git commit --amend --no-edit -S" origin/main
git push --force-with-lease
```

Commits made in GitHub's web editor are signed by GitHub and count as verified.

## Making a change

- One logical change per pull request. Fill in the pull request template, including **Testing** and **AI disclosure**.
- Run the tests (see the template's checklist and [BUILDING.md](BUILDING.md)). Build and run what you changed yourself.
- Never commit secrets, keys, game files, build output or local data (account files, logs, the game SDK).
- Security problems: never in a public issue or pull request. Follow [SECURITY.md](SECURITY.md).
- Follow the [Code of Conduct](CODE_OF_CONDUCT.md).

By contributing you agree that your contribution is licensed under this repository's [licence](LICENSE).
