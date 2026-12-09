## Summary

<!-- What does this change and why? One logical change per pull request.
     Link the issue it fixes: "Fixes #123". -->

## Testing

<!-- REQUIRED. How did you verify it? For example:
     - "Release|x64 build clean; dotnet build of launcher/ clean"
     - "node conformance/run.mjs passes against my test backend (milestones A-D)"
     - "game reached the main menu; invite -> accept -> match together -> leave with two clients"
     Pull requests without test evidence are not merged. -->

## Screenshots

<!-- For anything visible: launcher pages, in-game UI. Delete if not relevant. -->

## AI disclosure

<!-- REQUIRED. Which AI model and version helped write this? Write "none" if none did. -->

**AI model used:**

## Checklist

- [ ] Builds clean (Release|x64 for the C++ projects; `dotnet build launcher` for the launcher)
- [ ] `node conformance/run.mjs` passes A-D against the reference backend (backend or conformance changes)
- [ ] `node --test server-kit/RVSupervisor/rv-supervisor.test.mjs` passes (supervisor changes)
- [ ] New or changed launcher / game API messages are described in `BACKEND-AGENT-GUIDE.md` and covered by the conformance kit
- [ ] I compiled and ran this myself - no unchecked AI output
- [ ] Every commit is signed and shows **Verified** on GitHub ([CONTRIBUTING.md](https://github.com/techwhipped/rvclient-selfhost/blob/main/CONTRIBUTING.md#signing-your-commits))
- [ ] No secrets, keys, game files, build output or local data (account files, logs) in this pull request
- [ ] Docs updated if behaviour or setup changed
