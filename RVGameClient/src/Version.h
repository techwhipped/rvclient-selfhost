// Version.h - single source of truth for the client build version.
//
// Bump this in lockstep with the release zip, CHANGELOG.txt, README-VOICE.txt, and the
// GitHub Release tag (see the rvclient-release-workflow). The auto-updater (Updater.cpp)
// compares this against the newest "vX.Y.Z-stable" release on the update repo.
#pragma once

namespace RVClient
{
    // Semantic "major.minor.patch". No leading 'v', no suffix.
    constexpr char kVersion[] = "1.7.91";

    // Release channel: "stable", or "beta.N" for a beta (pre-release) build - a beta is always numbered for the NEXT
    // stable version (kVersion "1.7.68" + "beta.1" = tag v1.7.68-beta.1). The zip's rvclient.version carries the same
    // tag; logs show it ("RVClient v1.7.68 (beta.1)"). Skill: rvclient-beta-release.
    constexpr char kChannel[] = "stable";
}
