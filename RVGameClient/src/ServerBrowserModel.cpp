// ServerBrowserModel.cpp - entries, statuses and list order for the Server page.
//
// The wording and the rules follow the rVclient launcher (ServerStatusText,
// RegionPage.EntriesOf/ServersOf, RegionInfo.HidesServer) so the game and the
// launcher describe a server the same way. Text is ASCII only: the game font
// is not known to carry the launcher's middle dot.
#include "ServerBrowserModel.h"

#include <algorithm>
#include <climits>

namespace ServerBrowserModel
{
	namespace
	{
		std::string Lower(std::string V)
		{
			for (char& C : V)
				if (C >= 'A' && C <= 'Z')
					C = (char)(C - 'A' + 'a');
			return V;
		}

		bool Contains(const std::vector<std::string>& List, const std::string& V)
		{
			return std::find(List.begin(), List.end(), V) != List.end();
		}

		int IndexOf(const std::vector<std::string>& List, const std::string& V)
		{
			auto It = std::find(List.begin(), List.end(), V);
			return It == List.end() ? -1 : (int)(It - List.begin());
		}

		// Open lobbies first, then a running match (a ticket waits for the
		// next lobby), then a server getting ready, then offline.
		int Rank(Tone T)
		{
			switch (T)
			{
			case Tone::Open: return 0;
			case Tone::Busy: return 1;
			case Tone::Wait: return 2;
			default: return 3;
			}
		}

		std::string Count(int N, const char* What)
		{
			return std::to_string(N) + (N == 1 ? " player " : " players ") + What;
		}

		std::string Join(const std::vector<std::string>& Parts, const char* Sep = " - ")
		{
			std::string Out;
			for (const std::string& P : Parts)
			{
				if (P.empty())
					continue;
				if (!Out.empty())
					Out += Sep;
				Out += P;
			}
			return Out;
		}

		int SecondsSince(const GameServer& S, uint64_t NowMs)
		{
			if (!S.FetchedAtMs || NowMs <= S.FetchedAtMs)
				return 0;
			return (int)((NowMs - S.FetchedAtMs) / 1000);
		}

		// The mode a server runs: the backend's name field, else the label.
		std::string ModeOf(const GameServer& S)
		{
			if (!S.Mode.empty())
				return S.Mode;
			const std::string C = ConfigForMode(S.Label);
			if (C == "playground-playground") return "Playground";
			if (C == "battleroyale-quad") return "Squads";
			if (C == "battleroyale-trio") return "Trios";
			if (C == "battleroyale-duo") return "Duos";
			return "Solos";
		}

		std::string ModeOfConfig(const std::string& Config)
		{
			const std::string C = Lower(Config);
			if (C.find("playground") != std::string::npos) return "Playground";
			if (C.find("quad") != std::string::npos || C.find("squad") != std::string::npos) return "Squads";
			if (C.find("trio") != std::string::npos) return "Trios";
			if (C.find("duo") != std::string::npos) return "Duos";
			if (C.find("solo") != std::string::npos) return "Solos";
			return Config;
		}

		bool DirectJoin(const GameServer& S)
		{
			if (S.DirectJoin >= 0)
				return S.DirectJoin == 1;
			return Lower(S.Label + " " + S.Mode).find("playground") != std::string::npos;
		}

		std::string MatchDetail(const GameServer& S, int Players, int Since)
		{
			std::vector<std::string> Parts;
			if (S.MatchRing >= 0 && S.MatchRings > 0)
				Parts.push_back("Ring " + std::to_string(S.MatchRing) + " of " +
					std::to_string(S.MatchRings));
			if (S.MatchFinalIn >= 0)
			{
				const int Left = S.MatchFinalIn - Since;
				Parts.push_back(Left <= 0 ? "final ring" : "final ring in " + Clock(Left));
			}
			if (S.MatchAlive >= 0)
				Parts.push_back(std::to_string(S.MatchAlive) + " left");
			else if (Players > 0)
				Parts.push_back(Count(Players, "playing"));
			if (S.MatchElapsed >= 0)
			{
				const int Minutes = (S.MatchElapsed + Since) / 60;
				Parts.push_back(Minutes < 1 ? "just started" : std::to_string(Minutes) + " min in");
			}
			return Join(Parts);
		}

		std::string MatchShort(const GameServer& S, int Since)
		{
			std::vector<std::string> Parts;
			if (S.MatchRing >= 0 && S.MatchRings > 0)
				Parts.push_back("ring " + std::to_string(S.MatchRing) + "/" + std::to_string(S.MatchRings));
			if (S.MatchAlive >= 0)
				Parts.push_back(std::to_string(S.MatchAlive) + " left");
			if (S.MatchElapsed >= 0)
				Parts.push_back(std::to_string((S.MatchElapsed + Since) / 60) + " min in");
			return Join(Parts, ", ");
		}

		std::string WaitingText(int N)
		{
			return N > 0 ? std::to_string(N) + " waiting" : "";
		}

		std::string HostOf(const std::string& Address)
		{
			const size_t Colon = Address.rfind(':');
			if (Colon == std::string::npos || Address.find(':') != Colon)
				return Address;
			return Address.substr(0, Colon);
		}

		// Several servers can run one mode on one entry (a spare server holds
		// the next lobby while a match runs). The best one leads; a running
		// match elsewhere becomes the extra line.
		ModeView Combine(const std::vector<const GameServer*>& Servers, uint64_t NowMs)
		{
			ModeView Best;
			int BestRank = INT_MAX;
			int Players = 0;
			std::string BusyExtra;
			for (const GameServer* S : Servers)
			{
				ModeView V = ViewOf(*S, NowMs);
				if (V.State != Tone::Down)
					Players += S->Players;
				if (V.State == Tone::Busy && BusyExtra.empty())
				{
					const std::string D = MatchDetail(*S, S->Players, SecondsSince(*S, NowMs));
					BusyExtra = "Spare server: a match being played" + (D.empty() ? "" : " - " + D);
				}
				if (Rank(V.State) < BestRank)
				{
					BestRank = Rank(V.State);
					Best = V;
				}
			}
			Best.Players = Players;
			if (Best.Extra.empty() && Best.State == Tone::Open && !BusyExtra.empty())
				Best.Extra = BusyExtra;
			return Best;
		}

		void FinishEntry(Entry& E)
		{
			const std::vector<std::string> Order = KnownModes();
			std::stable_sort(E.Modes.begin(), E.Modes.end(), [&](const ModeView& A, const ModeView& B)
			{
				int Ia = IndexOf(Order, A.Mode), Ib = IndexOf(Order, B.Mode);
				if (Ia < 0) Ia = 100;
				if (Ib < 0) Ib = 100;
				if (Ia != Ib) return Ia < Ib;
				return A.Mode < B.Mode;
			});
			E.ModesTotal = (int)E.Modes.size();
			E.ModesOpen = 0;
			E.ModesOnline = 0;
			E.Players = 0;
			int BestRank = 3;
			for (const ModeView& M : E.Modes)
			{
				if (M.State == Tone::Open) ++E.ModesOpen;
				if (M.State != Tone::Down) ++E.ModesOnline;
				E.Players += M.Players;
				BestRank = std::min(BestRank, Rank(M.State));
			}
			static const Tone ByRank[] = { Tone::Open, Tone::Busy, Tone::Wait, Tone::Down };
			E.Best = E.Modes.empty() ? Tone::Down : ByRank[BestRank];
		}

		// Auto and Preferred: per mode, the best state across the entries the
		// backend would consider, named after the entry that has it.
		void AggregateModes(Entry& Target, const std::vector<const Entry*>& From, bool InOrder)
		{
			for (const std::string& Mode : KnownModes())
			{
				const ModeView* Pick = nullptr;
				const Entry* PickEntry = nullptr;
				int Players = 0;
				int OpenCount = 0;
				for (const Entry* E : From)
				{
					const ModeView* V = FindMode(*E, Mode);
					if (!V)
						continue;
					Players += V->Players;
					if (V->State == Tone::Open)
						++OpenCount;
					bool Better = !Pick || Rank(V->State) < Rank(Pick->State);
					// Same state: Auto prefers the lower ping, Preferred the
					// earlier favorite (the list is already in that order).
					if (!Better && Pick && Rank(V->State) == Rank(Pick->State) && !InOrder &&
						E->PingMs >= 0 && (PickEntry->PingMs < 0 || E->PingMs < PickEntry->PingMs))
						Better = true;
					if (Better)
					{
						Pick = V;
						PickEntry = E;
					}
				}
				if (!Pick)
					continue;
				ModeView M = *Pick;
				M.Players = Players;
				M.Extra.clear();
				if (Pick->State == Tone::Open)
				{
					M.Headline = OpenCount == 1 ? "Open on " + PickEntry->Name
						: "Open on " + std::to_string(OpenCount) + " servers";
					M.Detail = (InOrder ? "First in your order: " : "Best ping: ") + PickEntry->Name +
						(PickEntry->PingMs >= 0 ? " (" + PingText(PickEntry->PingMs) + ")" : "") +
						(Pick->Detail.empty() ? "" : " - " + Pick->Detail);
				}
				else
					M.Detail = PickEntry->Name + (Pick->Detail.empty() ? "" : " - " + Pick->Detail);
				M.Short = Join({ (InOrder ? "first: " : "best: ") + PickEntry->Name +
					(PickEntry->PingMs >= 0 ? " (" + PingText(PickEntry->PingMs) + ")" : ""), Pick->Short }, ", ");
				Target.Modes.push_back(M);
			}
			FinishEntry(Target);
			int Ping = -1;
			for (const Entry* E : From)
				if (E->PingMs >= 0 && (Ping < 0 || E->PingMs < Ping))
					Ping = E->PingMs;
			Target.PingMs = Ping;
		}

		ModeView PrivateView(const PrivateOption& P, const PrivateMode& M)
		{
			ModeView V;
			V.Mode = ModeOfConfig(M.Config);
			V.Config = M.Config;
			V.Players = M.Players;
			if (M.Off)
			{
				V.State = Tone::Down;
				V.Headline = "Turned off";
				V.Detail = P.IsOwner ? "Turn it on in the rVclient launcher" : "Its owner has turned it off";
			}
			else if (!M.Alive)
			{
				V.State = Tone::Wait;
				V.Headline = "Getting ready";
				V.Detail = "The server is starting";
			}
			else if (M.Joinable)
			{
				V.State = Tone::Open;
				V.Joinable = true;
				V.Headline = "Open - join any time";
				V.Detail = M.Players > 0 ? Count(M.Players, "here now") : "Nobody here yet";
				V.Short = M.Players > 0 ? std::to_string(M.Players) + " here" : "";
			}
			else
			{
				V.State = Tone::Busy;
				V.Headline = "Match being played";
				V.Detail = M.Players > 0 ? Count(M.Players, "playing") : "";
			}
			return V;
		}
	}

	std::vector<std::string> KnownModes()
	{
		return { "Solos", "Duos", "Trios", "Squads", "Playground", "Snowball" };
	}

	std::string ConfigForMode(const std::string& Mode)
	{
		const std::string M = Lower(Mode);
		if (M.find("playground") != std::string::npos) return "playground-playground";
		if (M.find("quad") != std::string::npos || M.find("squad") != std::string::npos) return "battleroyale-quad";
		if (M.find("trio") != std::string::npos) return "battleroyale-trio";
		if (M.find("duo") != std::string::npos) return "battleroyale-duo";
		return "battleroyale-solo";
	}

	std::string Clock(int Seconds)
	{
		if (Seconds < 0)
			Seconds = 0;
		const int S = Seconds % 60;
		return std::to_string(Seconds / 60) + ":" + (S < 10 ? "0" : "") + std::to_string(S);
	}

	std::string PingText(int PingMs)
	{
		return PingMs >= 0 ? std::to_string(PingMs) + " ms" : "-";
	}

	std::string ShowName(Show S)
	{
		switch (S)
		{
		case Show::All: return "All servers";
		case Show::Official: return "Official";
		case Show::Community: return "Community";
		case Show::Mine: return "My servers";
		case Show::Favorites: return "Preferred";
		default: return "";
		}
	}

	std::string SortName(Sort O)
	{
		switch (O)
		{
		case Sort::Availability: return "Open first";
		case Sort::Ping: return "Ping";
		case Sort::Players: return "Players";
		case Sort::Name: return "Name";
		default: return "";
		}
	}

	ModeView ViewOf(const GameServer& S, uint64_t NowMs)
	{
		ModeView V;
		V.Mode = ModeOf(S);
		V.Config = ConfigForMode(V.Mode);
		V.Players = S.Players;
		const int Since = SecondsSince(S, NowMs);
		const bool Direct = DirectJoin(S);
		if (S.State == "online")
		{
			if (Direct)
			{
				V.State = Tone::Open;
				V.Joinable = true;
				V.Headline = "Open - join any time";
				V.Detail = S.Players > 0 ? Count(S.Players, "here now") : "Nobody here yet - be the first";
				V.Short = S.Players > 0 ? std::to_string(S.Players) + " here" : "";
				return V;
			}
			const bool MatchNoLobby = S.LobbyOpen == 0 || (S.LobbyOpen < 0 && S.InMatch);
			if (MatchNoLobby)
			{
				V.State = Tone::Busy;
				V.Ticking = true;
				V.Headline = "Match being played";
				const std::string D = MatchDetail(S, S.Players, Since);
				V.Detail = "Next lobby opens when it ends" + (D.empty() ? "" : " - " + D);
				V.Short = MatchShort(S, Since);
				return V;
			}
			const bool Split = S.LobbyPlayers >= 0 && S.MatchPlayers >= 0 && S.LobbyOpen == 1 && S.HasMatch;
			if (Split)
			{
				const std::string D = MatchDetail(S, S.MatchPlayers, Since);
				V.Extra = "Spare server: a match being played" + (D.empty() ? "" : " - " + D);
				V.Ticking = true;
			}
			const int Waiting = Split ? S.LobbyPlayers : S.Players;
			V.State = Tone::Open;
			V.Joinable = true;
			if (S.LaunchIn >= 0)
			{
				const int Left = S.LaunchIn - Since;
				V.Ticking = true;
				V.Headline = "Open - join now";
				V.Detail = (Left < 1 ? std::string("Match starting now") : "Match starts in " + Clock(Left)) +
					(Waiting > 0 ? " - " + Count(Waiting, "waiting") : "");
				V.Short = Join({ Left < 1 ? std::string("starting now") : "starts in " + Clock(Left),
					WaitingText(Waiting) }, ", ");
			}
			else if (Waiting == 0)
			{
				V.Headline = "Open - waiting for players";
				V.Detail = "The countdown starts once players join";
			}
			else
			{
				V.Headline = "Open - join now";
				V.Detail = Count(Waiting, "waiting");
				V.Short = WaitingText(Waiting);
			}
			return V;
		}
		if (S.State == "starting")
		{
			V.State = Tone::Wait;
			V.Headline = "Getting ready";
			V.Detail = "Starting up - usually under a minute";
			return V;
		}
		if (S.State == "restarting")
		{
			V.State = Tone::Wait;
			V.Headline = Direct ? "Restarting" : "New lobby opening soon";
			V.Detail = Direct ? "Back in a moment" : "The last match just ended";
			return V;
		}
		V.State = Tone::Down;
		V.Players = 0;
		V.Headline = "Offline";
		V.Detail = "Not running right now";
		return V;
	}

	const ModeView* FindMode(const Entry& E, const std::string& Mode)
	{
		const std::string Want = Lower(Mode);
		for (const ModeView& M : E.Modes)
			if (Lower(M.Mode) == Want)
				return &M;
		return nullptr;
	}

	std::vector<Entry> BuildEntries(const Account& A, const std::vector<GameServer>& Servers,
		uint64_t NowMs)
	{
		std::vector<Entry> Out;

		auto AddServers = [&](Entry& E, const std::vector<const GameServer*>& Mine)
		{
			std::vector<std::string> Modes;
			for (const GameServer* S : Mine)
			{
				const std::string M = ModeOf(*S);
				if (!Contains(Modes, M))
					Modes.push_back(M);
				if (S->PingMs >= 0 && (E.PingMs < 0 || S->PingMs < E.PingMs))
					E.PingMs = S->PingMs;
			}
			for (const std::string& M : Modes)
			{
				std::vector<const GameServer*> Group;
				for (const GameServer* S : Mine)
					if (ModeOf(*S) == M)
						Group.push_back(S);
				E.Modes.push_back(Combine(Group, NowMs));
			}
			FinishEntry(E);
		};

		for (const RegionOption& R : A.Regions)
		{
			if (R.Hosted == "community")
				continue;
			Entry E;
			E.Kind = EntryKind::Official;
			E.Key = R.Key;
			E.Name = R.Name.empty() ? R.Key : R.Name;
			E.Sub = "This community's servers";
			E.RegionKey = R.Key;
			E.RegionName = E.Name;
			E.Hidden = Contains(A.Hidden, R.Key);
			std::vector<const GameServer*> Mine;
			for (const GameServer& S : Servers)
				if (S.Hosted != "community" && S.Region == R.Key)
					Mine.push_back(&S);
			AddServers(E, Mine);
			Out.push_back(E);
		}

		for (const CommunityOption& C : A.Community)
		{
			Entry E;
			E.Kind = EntryKind::Community;
			E.Key = C.Key;
			E.Name = C.Name.empty() ? C.Key : C.Name;
			E.RegionKey = C.Region;
			E.RegionName = C.RegionName;
			E.Owner = C.Owner;
			E.Kit = C.Kit;
			E.KitOutdated = C.KitOutdated;
			E.Skipped = C.KitOutdated && A.RequireUpdated;
			E.Sub = Join({ "Community", C.RegionName, C.Owner.empty() ? "" : "hosted by " + C.Owner });
			E.HiddenByPolicy = A.OfficialOnly;
			E.Hidden = A.OfficialOnly || Contains(A.Hidden, C.Key);
			const std::string Host = HostOf(C.Address);
			std::vector<const GameServer*> Mine;
			for (const GameServer& S : Servers)
				if (S.Hosted == "community" &&
					(S.Host == E.Name || (!S.Ip.empty() && !Host.empty() && S.Ip == Host)))
					Mine.push_back(&S);
			AddServers(E, Mine);
			Out.push_back(E);
		}

		for (const PrivateOption& P : A.Private)
		{
			Entry E;
			E.Kind = EntryKind::Private;
			E.Key = P.Key;
			E.Name = P.Name.empty() ? "Private server" : P.Name;
			E.Owner = P.OwnerName;
			E.Sub = Join({ "Private",
				P.IsOwner ? "yours" : (P.OwnerName.empty() ? "" : "shared by " + P.OwnerName),
				P.Network ? "over your VPN network" : "" });
			E.Hidden = Contains(A.Hidden, P.Key);
			if (P.HaveStatus)
				for (const PrivateMode& M : P.Modes)
					E.Modes.push_back(PrivateView(P, M));
			else
				for (const std::string& Config : P.Configs)
				{
					ModeView V;
					V.Mode = ModeOfConfig(Config);
					V.Config = Config;
					V.State = Tone::Wait;
					V.Headline = "Status not known yet";
					E.Modes.push_back(V);
				}
			FinishEntry(E);
			Out.push_back(E);
		}

		for (Entry& E : Out)
		{
			E.FavoriteRank = IndexOf(A.Favorites, E.Key);
			E.Selected = A.Region == E.Key;
		}

		// Matchmaking choices go first. Auto weighs every public server the
		// backend may use; Preferred walks the favorites in order.
		std::vector<const Entry*> Usable, Favs;
		for (const Entry& E : Out)
			if (!E.Hidden && !E.Skipped && E.Kind != EntryKind::Private)
				Usable.push_back(&E);
		for (const std::string& Key : A.Favorites)
			for (const Entry& E : Out)
				if (E.Key == Key && !E.Hidden && !E.Skipped)
					Favs.push_back(&E);

		std::vector<Entry> Head;
		{
			Entry Auto;
			Auto.Kind = EntryKind::Auto;
			Auto.Key = "auto";
			Auto.Name = "Auto";
			Auto.Sub = "Recommended - fills your match with other players";
			Auto.Selected = A.Region == "auto";
			AggregateModes(Auto, Usable, false);
			Head.push_back(Auto);
		}
		if (!Favs.empty())
		{
			Entry Pref;
			Pref.Kind = EntryKind::Preferred;
			Pref.Key = "preferred";
			Pref.Name = "Preferred regions";
			std::vector<std::string> Names;
			for (const Entry* E : Favs)
				Names.push_back(E->Name);
			Pref.Sub = "First open lobby in your order: " + Join(Names, ", ");
			Pref.Selected = A.Region == "preferred";
			AggregateModes(Pref, Favs, true);
			Head.push_back(Pref);
		}
		Out.insert(Out.begin(), Head.begin(), Head.end());
		return Out;
	}

	std::string Summary(const Entry& E, const std::string& Mode)
	{
		if (E.Hidden)
			return E.HiddenByPolicy ? "Community servers are turned off"
				: "Hidden - turn it on to use it";
		if (E.Skipped)
			return "Skipped - its host runs an outdated server kit";
		if (!Mode.empty())
		{
			const ModeView* V = FindMode(E, Mode);
			if (!V)
				return "No " + Mode + " server here";
			return V->Headline + (V->Short.empty() ? "" : " - " + V->Short);
		}
		if (E.ModesTotal == 0)
			return E.Kind == EntryKind::Auto || E.Kind == EntryKind::Preferred
				? "No servers to choose from" : "No servers listed";
		if (E.Best == Tone::Down)
			return "Offline";
		int Busy = 0, Wait = 0;
		for (const ModeView& M : E.Modes)
		{
			if (M.State == Tone::Busy) ++Busy;
			if (M.State == Tone::Wait) ++Wait;
		}
		std::vector<std::string> Parts;
		// Keep the list row short: the ping sits at the right edge and a long
		// summary used to wrap under it. The full wording stays in PanelText.
		if (E.ModesOpen > 0)
			Parts.push_back(std::to_string(E.ModesOpen) + "/" + std::to_string(E.ModesTotal) +
				(E.ModesTotal == 1 ? " mode" : " modes"));
		else if (Busy > 0)
			Parts.push_back(std::to_string(Busy) + " in match");
		if (E.ModesOpen > 0 && Busy > 0)
			Parts.push_back(std::to_string(Busy) + " in match");
		if (E.ModesOpen == 0 && Busy == 0 && Wait > 0)
			Parts.push_back("Getting ready");
		Parts.push_back(E.Players > 0 ? std::to_string(E.Players) + " online" : "nobody playing");
		return Join(Parts);
	}

	std::vector<ListItem> BuildList(const std::vector<Entry>& Entries, Show S,
		const std::string& Mode, Sort O)
	{
		auto ToneOf = [&](const Entry& E)
		{
			if (Mode.empty())
				return E.Best;
			const ModeView* V = FindMode(E, Mode);
			return V ? V->State : Tone::Down;
		};
		auto PlayersOf = [&](const Entry& E)
		{
			if (Mode.empty())
				return E.Players;
			const ModeView* V = FindMode(E, Mode);
			return V ? V->Players : 0;
		};
		auto PingKey = [](const Entry& E) { return E.PingMs >= 0 ? E.PingMs : INT_MAX; };

		std::vector<int> Choices, Normal, Parked;
		for (int I = 0; I < (int)Entries.size(); ++I)
		{
			const Entry& E = Entries[I];
			const bool Choice = E.Kind == EntryKind::Auto || E.Kind == EntryKind::Preferred;
			bool Keep = false;
			switch (S)
			{
			case Show::All: Keep = true; break;
			case Show::Official: Keep = E.Kind == EntryKind::Official; break;
			case Show::Community: Keep = E.Kind == EntryKind::Community; break;
			case Show::Mine: Keep = E.Kind == EntryKind::Private; break;
			case Show::Favorites: Keep = E.FavoriteRank >= 0 || E.Kind == EntryKind::Preferred; break;
			default: break;
			}
			if (!Keep)
				continue;
			if (!Mode.empty() && !Choice && !FindMode(E, Mode) && !E.Hidden)
				continue;
			if (Choice)
				Choices.push_back(I);
			else if (E.Hidden || E.Skipped)
				Parked.push_back(I);
			else
				Normal.push_back(I);
		}

		auto ByName = [&](int A, int B) { return Entries[A].Name < Entries[B].Name; };
		if (S == Show::Favorites)
			std::stable_sort(Normal.begin(), Normal.end(), [&](int A, int B)
			{
				return Entries[A].FavoriteRank < Entries[B].FavoriteRank;
			});
		else
			std::stable_sort(Normal.begin(), Normal.end(), [&](int A, int B)
			{
				const Entry& Ea = Entries[A];
				const Entry& Eb = Entries[B];
				switch (O)
				{
				case Sort::Availability:
					if (Rank(ToneOf(Ea)) != Rank(ToneOf(Eb)))
						return Rank(ToneOf(Ea)) < Rank(ToneOf(Eb));
					if (PingKey(Ea) != PingKey(Eb))
						return PingKey(Ea) < PingKey(Eb);
					return Ea.Name < Eb.Name;
				case Sort::Ping:
					if (PingKey(Ea) != PingKey(Eb))
						return PingKey(Ea) < PingKey(Eb);
					return Ea.Name < Eb.Name;
				case Sort::Players:
					if (PlayersOf(Ea) != PlayersOf(Eb))
						return PlayersOf(Ea) > PlayersOf(Eb);
					return PingKey(Ea) < PingKey(Eb);
				default:
					return Ea.Name < Eb.Name;
				}
			});
		std::stable_sort(Parked.begin(), Parked.end(), ByName);

		std::vector<ListItem> Out;
		auto Header = [&](const std::string& Title)
		{
			ListItem H;
			H.Header = true;
			H.Title = Title;
			Out.push_back(H);
		};
		auto Item = [&](int I)
		{
			ListItem L;
			L.EntryIndex = I;
			Out.push_back(L);
		};

		if (!Choices.empty())
		{
			Header("MATCHMAKING");
			for (int I : Choices)
				Item(I);
		}
		if (S == Show::Favorites)
		{
			if (!Normal.empty())
				Header("YOUR ORDER");
			for (int I : Normal)
				Item(I);
		}
		else if (O == Sort::Availability)
		{
			static const char* Titles[] = { "OPEN NOW", "MATCH IN PROGRESS", "GETTING READY", "OFFLINE" };
			int Last = -1;
			for (int I : Normal)
			{
				const int R = Rank(ToneOf(Entries[I]));
				if (R != Last)
				{
					Header(Titles[R]);
					Last = R;
				}
				Item(I);
			}
		}
		else
		{
			if (!Normal.empty())
				Header(S == Show::Mine ? "MY SERVERS" : "SERVERS");
			for (int I : Normal)
				Item(I);
		}
		if (!Parked.empty())
		{
			Header("HIDDEN OR OUTDATED (" + std::to_string(Parked.size()) + ") - TURN ONE ON TO USE IT");
			for (int I : Parked)
				Item(I);
		}
		return Out;
	}
}
