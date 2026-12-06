// ServerBrowserModel.h - data model for the in-game Server page.
//
// Plain C++ with no engine types, so it can be tested outside the game. The
// page shows the same entries as the rVclient launcher's Servers page: the
// matchmaking choices (Auto, Preferred), every official region, and every
// community server. Each entry lists its modes with the launcher's status
// wording, so the player can see at a glance which lobbies take players now.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ServerBrowserModel
{
	// One address a server answers on. A box can offer several (multiple public
	// IPs, or an IPv4 and an IPv6 path); the client measures every one and the
	// backend places the ticket on the fastest.
	struct Endpoint
	{
		std::string Ip;
		int Port = 0;
	};

	// One game server, as the backend's server_status lists it.
	struct GameServer
	{
		std::string Label;      // "East Asia Solos"
		std::string Mode;       // "Solos"
		std::string State;      // online, starting, restarting, offline
		std::string Ip;         // primary endpoint
		int Port = 0;
		std::vector<Endpoint> Endpoints; // primary first; ip/port above are the primary
		std::string Region;     // region key
		std::string RegionName;
		std::string Hosted;     // official or community
		std::string Host;       // community host name
		std::string Owner;
		std::string Kit;
		bool KitOutdated = false;
		bool Spectatable = false;
		int DirectJoin = -1;    // -1 unknown, 0 no, 1 yes
		bool PortHidden = false; // port_hidden: the port is this account's stand-in (2026-11-26) - never UDP-pinged
		bool Anycast = false;    // anycast: behind DDoS protection (2026-11-27) - ICMP is answered by the protection, never used
		int Players = 0;
		bool InMatch = false;
		int LobbyOpen = -1;     // -1 unknown, 0 no, 1 yes
		int LaunchIn = -1;      // seconds at fetch time, -1 none
		int LobbyPlayers = -1;
		int MatchPlayers = -1;
		bool HasMatch = false;
		int MatchElapsed = -1;  // seconds at fetch time
		int MatchRing = -1;
		int MatchRings = -1;
		int MatchFinalIn = -1;  // seconds at fetch time
		int MatchAlive = -1;
		int PingMs = -1;
		uint64_t FetchedAtMs = 0;
	};

	struct RegionOption
	{
		std::string Key;
		std::string Name;
		std::string Hosted;     // official, mixed or community
	};

	struct CommunityOption
	{
		std::string Key;        // community:node-...
		std::string Name;
		std::string Region;
		std::string RegionName;
		std::string Address;
		std::string Kit;
		std::string Owner;
		bool KitOutdated = false;
	};

	// A private server: the player's own, or one a friend shared with them.
	// region_info lists the matchmaking key; private_servers adds the status.
	struct PrivateMode
	{
		std::string Config;     // battleroyale-solo, playground-playground
		bool Off = false;
		bool Alive = false;
		bool Joinable = false;
		int Players = 0;
	};

	struct PrivateOption
	{
		std::string Key;        // private:...
		std::string Id;
		std::string Name;
		std::string Address;
		std::string OwnerName;
		bool Network = false;   // reached over Tailscale or Radmin VPN
		bool IsOwner = false;
		bool HaveStatus = false;
		std::vector<std::string> Configs; // from region_info
		std::vector<PrivateMode> Modes;   // from private_servers
	};

	// The account's matchmaking settings, from the backend's region_info.
	struct Account
	{
		std::string Region;     // auto, preferred, a region key or a community key
		std::vector<RegionOption> Regions;
		std::vector<CommunityOption> Community;
		std::vector<PrivateOption> Private;
		std::vector<std::string> Hidden;
		std::vector<std::string> Favorites; // in priority order
		bool OfficialOnly = false;
		bool RequireUpdated = true;
		std::string LatestKit;
		std::string LeaderName; // set when a party leader controls the region
		std::string LeaderRegion;
		int MaxPingMs = 0;      // matchmaking ping ceiling; 0 = the backend default (160 ms)
		// Willing to be dropped into a match already running (a bot takeover). On unless the
		// player turns it off, in which case matchmaking only ever offers them a barge.
		bool JoinInProgress = true;
	};

	enum class Tone { Open, Busy, Wait, Down };

	// One mode on one entry, worded like the launcher's server status.
	struct ModeView
	{
		std::string Mode;
		std::string Config;     // matchmaking config, e.g. battleroyale-duo
		Tone State = Tone::Down;
		std::string Headline;   // "Open - join now"
		std::string Detail;     // "Match starts in 0:42 - 12 players waiting"
		std::string Short;      // "starts in 0:42, 12 waiting", for a one-line row
		std::string Extra;      // spare server line, may be empty
		int Players = 0;
		bool Joinable = false;  // a lobby takes players now
		bool Ticking = false;   // the text has a live countdown
	};

	enum class EntryKind { Auto, Preferred, Official, Community, Private };

	struct Entry
	{
		EntryKind Kind = EntryKind::Official;
		std::string Key;        // the set_region value
		std::string Name;
		std::string Sub;        // "Official", "Community - South America - hosted by x"
		std::string RegionKey;
		std::string RegionName;
		std::string Owner;
		std::string Kit;
		bool KitOutdated = false;
		bool Skipped = false;   // matchmaking skips it (outdated kit)
		bool Hidden = false;
		bool HiddenByPolicy = false; // community servers turned off above
		bool Selected = false;  // the account's matchmaking choice
		int FavoriteRank = -1;
		int PingMs = -1;
		int Players = 0;
		int ModesOpen = 0;
		int ModesOnline = 0;
		int ModesTotal = 0;
		Tone Best = Tone::Down;
		std::vector<ModeView> Modes;
	};

	enum class Show { All, Official, Community, Mine, Favorites, Count };
	enum class Sort { Availability, Ping, Players, Name, Count };

	struct ListItem
	{
		bool Header = false;
		std::string Title;      // header text
		int EntryIndex = -1;    // into the entries vector
	};

	// Builds every entry with its modes. NowMs ticks the countdowns.
	std::vector<Entry> BuildEntries(const Account& A, const std::vector<GameServer>& Servers,
		uint64_t NowMs);

	// The list the page shows: entries filtered, sorted and grouped. Mode is
	// empty for every mode, otherwise only that mode decides the order.
	std::vector<ListItem> BuildList(const std::vector<Entry>& Entries, Show S,
		const std::string& Mode, Sort O);

	// The view of one server, worded like the launcher.
	ModeView ViewOf(const GameServer& S, uint64_t NowMs);

	// The view of one mode on an entry, or null when the entry lacks it.
	const ModeView* FindMode(const Entry& E, const std::string& Mode);

	// The one-line summary under an entry's name.
	std::string Summary(const Entry& E, const std::string& Mode);

	std::string ConfigForMode(const std::string& Mode);
	std::string ShowName(Show S);
	std::string SortName(Sort O);
	std::string PingText(int PingMs);
	std::string Clock(int Seconds);
	std::vector<std::string> KnownModes();
}
