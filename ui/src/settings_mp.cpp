// banana-ui: Nintendo DS Multiplayer page (settings_mp.cpp), opened from a DS game's page (X in the library).
// Launches pixelado-core-bananads directly over local Wi-Fi through /data/banana/mp/run-nds-mp (or
// /usr/libexec/banana/run-nds-mp) without touching stock single-player BananaDS or SuperDrastic.
#include "settings.h"
#include "settings_draw.h"
#include "lang.h"
#include "get_list.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstdlib>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <unistd.h>

using rnds::Color;

namespace banana
{
	namespace
	{
		enum MpRow { MP_HOST_MC, MP_HOST_DLP, MP_JOIN_MC, MP_JOIN_DLP, MP_PLAYERS, MP_COUNT };
		static const int MP_PLAYER_COUNTS[] = { 2, 3, 4, 8 };
		static const int MP_PLAYER_NUM = 4;
		static const size_t MP_RECENT_MAX = 5;

		bool validIpv4(const std::string& s)
		{
			struct in_addr a;
			return !s.empty() && inet_pton(AF_INET, s.c_str(), &a) == 1;
		}

		std::string trimStr(const std::string& s)
		{
			size_t a = s.find_first_not_of(" \t\r\n");
			if (a == std::string::npos) return "";
			return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
		}

		std::string baseName(const std::string& f)
		{
			size_t d = f.rfind('.');
			return d == std::string::npos || d == 0 ? f : f.substr(0, d);
		}

		// Local IPv4 address for Host display: prefers wlan0, falls back to any UP non-loopback interface (USB Ethernet).
		std::string localIpv4()
		{
			struct ifaddrs* ifs = nullptr;
			if (getifaddrs(&ifs) != 0 || !ifs) return "";
			std::string wlan, other;
			for (struct ifaddrs* i = ifs; i; i = i->ifa_next)
			{
				if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
				if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
				char buf[INET_ADDRSTRLEN] = {};
				const auto* sin = reinterpret_cast<const struct sockaddr_in*>(i->ifa_addr);
				if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;
				std::string name = i->ifa_name ? i->ifa_name : "";
				if (name == "wlan0") { wlan = buf; break; }
				if (other.empty()) other = buf;
			}
			freeifaddrs(ifs);
			return !wlan.empty() ? wlan : other;
		}

		std::string biosDir()
		{
			if (const char* b = getenv("BANANADS_BIOS"); b && *b) return b;
			if (const char* r = getenv("BANANA_DS_ROOT"); r && *r) return std::string(r) + "/bios";
			return "/data/bios";
		}

		bool hasFileOfSize(const std::string& dir, const std::vector<const char*>& names, const std::vector<off_t>& sizes)
		{
			for (const char* n : names)
			{
				struct stat st;
				if (stat((dir + "/" + n).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
				for (off_t sz : sizes) if (st.st_size == sz) return true;
			}
			return false;
		}

		// Matches pixelado-core-bananads's load_user_firmware() exact file names and sizes.
		std::string missingBiosFiles()
		{
			const std::string dir = biosDir();
			std::vector<std::string> miss;
			if (!hasFileOfSize(dir, { "bios7.bin", "biosnds7.rom", "bios7.rom", "nds_bios_arm7.bin" }, { 0x4000 }))
				miss.push_back("bios7.bin (16 KB)");
			if (!hasFileOfSize(dir, { "bios9.bin", "biosnds9.rom", "bios9.rom", "nds_bios_arm9.bin" }, { 0x1000 }))
				miss.push_back("bios9.bin (4 KB)");
			if (!hasFileOfSize(dir, { "firmware.bin", "nds_firmware.bin", "firmware.rom", "fw.bin" }, { 0x20000, 0x40000, 0x80000 }))
				miss.push_back("firmware.bin (128/256/512 KB)");
			std::string out;
			for (size_t i = 0; i < miss.size(); i++)
			{
				if (i) out += ", ";
				out += miss[i];
			}
			return out;
		}

		bool hasCoreBinary()
		{
			if (const char* e = getenv("BANANADS_MP_EMU"); e && *e) return access(e, F_OK) == 0;
			return access("/data/banana/mp/pixelado-core-bananads", F_OK) == 0
				|| access("/usr/bin/pixelado-core-bananads", F_OK) == 0
				|| access("/data/store/apps/pixelado-party/cores/ds/pixelado-core-bananads", F_OK) == 0;
		}

		std::string mpRunCommand()
		{
			if (access("/data/banana/mp/run-nds-mp", F_OK) == 0)
				return "/bin/sh /data/banana/mp/run-nds-mp %ROM%";
			return "/usr/libexec/banana/run-nds-mp %ROM%";
		}

		std::string subnetPrefix(const std::string& ip)
		{
			size_t dot = ip.rfind('.');
			return dot != std::string::npos ? ip.substr(0, dot + 1) : "";
		}
	}

	void Settings::mpRefresh()
	{
		mpIp = localIpv4();
		mpBiosMissing = missingBiosFiles();
		mpRecentIps.clear();
		for (const auto& raw : bsync::readListLines(data + "/nds-mp-ips.txt"))
		{
			std::string s = trimStr(raw);
			if (validIpv4(s) && std::find(mpRecentIps.begin(), mpRecentIps.end(), s) == mpRecentIps.end())
			{
				mpRecentIps.push_back(s);
				if (mpRecentIps.size() >= MP_RECENT_MAX) break;
			}
		}
		if (mpMcIpIdx > (int)mpRecentIps.size()) mpMcIpIdx = 0;
		if (mpDlpIpIdx > (int)mpRecentIps.size() + 1) mpDlpIpIdx = 0;
	}

	void Settings::openMultiplayer()
	{
		mpRow = 0;
		mpBiosWarn = false;
		mpPendingDlp = false;
		message.clear();
		mpRefresh();
		page = MULTIPLAYER;
	}

	Settings::Result Settings::mpStartSession(const std::string& wifiLocal, bool firmwareBoot)
	{
		mpRefresh();
		if (mpIp.empty())
		{
			message = "Wi-Fi is not connected: connect to a local network in Settings > Network first.";
			return MOVED;
		}
		if (!hasCoreBinary())
		{
			message = "pixelado-core-bananads not found in /data/banana/mp/ or /usr/bin/.";
			return MOVED;
		}
		launchOverride.clear();
		launchOverride.runCmd = mpRunCommand();
		launchOverride.skipCompanion = true;
		launchOverride.firmwareBoot = firmwareBoot;
		launchOverride.env.push_back({ "BANANADS_WIFI_LOCAL", wifiLocal });
		launchOverride.env.push_back({ "BANANADS_WIFI_LAZY", "1" });
		if (wifiLocal == "host")
			launchOverride.env.push_back({ "BANANADS_WIFI_LOCAL_PLAYERS", std::to_string(MP_PLAYER_COUNTS[mpPlayersIdx]) });
		else
			launchOverride.env.push_back({ "BANANADS_WIFI_LOCAL_JOIN_RETRY_S", "30" });
		if (firmwareBoot)
			launchOverride.env.push_back({ "BANANADS_MP_BOOT", "firmware" });
		launchPath = pgPath;
		close();
		return LAUNCH;
	}

	Settings::Result Settings::finishMpIpEntry()
	{
		std::string a = trimStr(pw);
		if (!validIpv4(a))
		{
			message = "Enter a valid IPv4 address (for example 192.168.1.42).";
			return MOVED;
		}
		pw.clear();
		// Keep up to MP_RECENT_MAX most recent host IPs, newest first.
		std::vector<std::string> ips = { a };
		for (const auto& old : mpRecentIps)
		{
			if (old != a && ips.size() < MP_RECENT_MAX) ips.push_back(old);
		}
		bsync::writeListLines(data + "/nds-mp-ips.txt", "DS Multiplayer: recent host IP addresses", ips);
		mpRecentIps = ips;
		mpMcIpIdx = 0;
		mpDlpIpIdx = 1;
		page = MULTIPLAYER;
		message.clear();
		return mpStartSession("join:" + a, mpPendingDlp);
	}

	Settings::Result Settings::pressMultiplayer(Key k)
	{
		if (mpBiosWarn)
		{
			if (k == Key::A || k == Key::B || k == Key::START) { mpBiosWarn = false; return MOVED; }
			return NONE;
		}
		const int mcN = (int)mpRecentIps.size() + 1;	// recent IPs + "Enter IP..."
		const int dlpN = (int)mpRecentIps.size() + 2;	// "Auto find" + recent IPs + "Enter IP..."
		switch (k)
		{
		case Key::UP: case Key::DOWN:
			message.clear();
			mpRow = (mpRow + (k == Key::UP ? MP_COUNT - 1 : 1)) % MP_COUNT;
			return MOVED;
		case Key::LEFT: case Key::RIGHT:
		{
			const int d = k == Key::LEFT ? -1 : 1;
			message.clear();
			if (mpRow == MP_PLAYERS) { mpPlayersIdx = (mpPlayersIdx + d + MP_PLAYER_NUM) % MP_PLAYER_NUM; return MOVED; }
			if (mpRow == MP_JOIN_MC) { mpMcIpIdx = (mpMcIpIdx + d + mcN) % mcN; return MOVED; }
			if (mpRow == MP_JOIN_DLP) { mpDlpIpIdx = (mpDlpIpIdx + d + dlpN) % dlpN; return MOVED; }
			return NONE;
		}
		case Key::Y:
		{
			if (mpRow != MP_JOIN_MC && mpRow != MP_JOIN_DLP) return NONE;
			mpRefresh();
			if (mpRow == MP_JOIN_DLP && !mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
			if (mpIp.empty()) { message = "Wi-Fi is not connected: connect to a local network in Settings > Network first."; return MOVED; }
			mpPendingDlp = mpRow == MP_JOIN_DLP;
			std::string pre = !mpRecentIps.empty() ? mpRecentIps[0] : subnetPrefix(mpIp);
			startEntry(ENTRY_MP_IP, mpPendingDlp ? "Host IP (Download Play)" : "Host IP address",
				mpPendingDlp ? "DS Download Play" : pgTitle, MULTIPLAYER, pre);
			entryHelp = "Enter the host handheld's IP address (shown on its Multiplayer screen), then press START to join.";
			return MOVED;
		}
		case Key::A:
		{
			message.clear();
			mpRefresh();
			if (mpRow == MP_PLAYERS)
			{
				mpPlayersIdx = (mpPlayersIdx + 1) % MP_PLAYER_NUM;
				return MOVED;
			}
			if (mpRow == MP_HOST_MC)
				return mpStartSession("host", false);
			if (mpRow == MP_HOST_DLP)
			{
				if (!mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
				return mpStartSession("host", false);
			}
			if (mpRow == MP_JOIN_MC)
			{
				if (mpIp.empty()) { message = "Wi-Fi is not connected: connect to a local network in Settings > Network first."; return MOVED; }
				if (mpMcIpIdx >= (int)mpRecentIps.size())
				{
					mpPendingDlp = false;
					std::string pre = !mpRecentIps.empty() ? mpRecentIps[0] : subnetPrefix(mpIp);
					startEntry(ENTRY_MP_IP, "Host IP address", pgTitle, MULTIPLAYER, pre);
					entryHelp = "Enter the host handheld's IP address (shown on its Multiplayer screen), then press START to join.";
					return MOVED;
				}
				const std::string ipPick = mpRecentIps[mpMcIpIdx];
				std::vector<std::string> ips = { ipPick };
				for (const auto& old : mpRecentIps) if (old != ipPick && ips.size() < MP_RECENT_MAX) ips.push_back(old);
				bsync::writeListLines(data + "/nds-mp-ips.txt", "DS Multiplayer: recent host IP addresses", ips);
				mpRecentIps = ips;
				mpMcIpIdx = 0;
				return mpStartSession("join:" + ipPick, false);
			}
			if (mpRow == MP_JOIN_DLP)
			{
				if (!mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
				if (mpIp.empty()) { message = "Wi-Fi is not connected: connect to a local network in Settings > Network first."; return MOVED; }
				if (mpDlpIpIdx == 0)
					return mpStartSession("autojoin", true);
				if (mpDlpIpIdx > (int)mpRecentIps.size())
				{
					mpPendingDlp = true;
					std::string pre = !mpRecentIps.empty() ? mpRecentIps[0] : subnetPrefix(mpIp);
					startEntry(ENTRY_MP_IP, "Host IP (Download Play)", "DS Download Play", MULTIPLAYER, pre);
					entryHelp = "Enter the host handheld's IP address (shown on its Multiplayer screen), then press START to join.";
					return MOVED;
				}
				const std::string ipPick = mpRecentIps[mpDlpIpIdx - 1];
				std::vector<std::string> ips = { ipPick };
				for (const auto& old : mpRecentIps) if (old != ipPick && ips.size() < MP_RECENT_MAX) ips.push_back(old);
				bsync::writeListLines(data + "/nds-mp-ips.txt", "DS Multiplayer: recent host IP addresses", ips);
				mpRecentIps = ips;
				mpDlpIpIdx = 1;
				return mpStartSession("join:" + ipPick, true);
			}
			return NONE;
		}
		case Key::B:
			message.clear();
			page = GAME;
			return MOVED;
		case Key::START:
			message.clear();
			close();
			return CLOSED;
		default: return NONE;
		}
	}

	Settings::Result Settings::touchMultiplayer(float cx, float cy)
	{
		(void)cx; (void)cy;
		if (mpBiosWarn)
		{
			if (downY >= 418 && downY <= 466) return pressMultiplayer(Key::B);
			if (downY >= 170 && downY <= 310) return pressMultiplayer(Key::A);
			return NONE;
		}
		if (downY >= 418 && downY <= 466)
		{
			if ((mpRow == MP_JOIN_MC || mpRow == MP_JOIN_DLP) && downX >= 220 && downX <= 420)
				return pressMultiplayer(Key::Y);
			return pressMultiplayer(downX < 320 ? Key::B : Key::A);
		}
		for (int r = 0; r < MP_COUNT; r++)
		{
			float ry = 82 + r * 64;
			if (downY < ry || downY > ry + 56) continue;
			if (r != mpRow) { mpRow = r; message.clear(); return MOVED; }
			if (r == MP_PLAYERS) return pressMultiplayer(downX < 320 ? Key::LEFT : Key::RIGHT);
			if ((r == MP_JOIN_MC || r == MP_JOIN_DLP) && downX >= 340 && downX <= 586)
				return pressMultiplayer(downX < 460 ? Key::LEFT : Key::RIGHT);
			return pressMultiplayer(Key::A);
		}
		return NONE;
	}

	void Settings::renderMultiplayer()
	{
		SPal p = pal(light);
		const Color warnCol = Color::hex(0xff8a96);

		if (mpBiosWarn)
		{
			beginScreen(0);
			box("screen", false, 0, 0, 640, 480);
			box("hero", false, 18, 20, 604, 436);
			icon("nds", 50, HEAD_ICON_Y, 3);
			text("DS Download Play", true, 17, 170, HEAD_SECTION_Y, warnCol, true, 1.4f);
			textFit("BIOS / firmware required", true, 30, 170, HEAD_LABEL_Y, 420, p.ink, true);
			textFit(biosDir(), true, 20, 170, HEAD_VALUE_Y, 420, p.muted, true);
			const std::string body = "Missing or invalid files in " + biosDir() + ":\n" + mpBiosMissing
				+ "\n\nCopy genuine Nintendo DS dumps (bios7.bin, bios9.bin, firmware.bin) into the bios folder on your BANANA card, then try again.";
			helpText(body, HELP_TOP, HELP_BOTTOM, p.ink);
			be->endScreen();

			beginScreen(1);
			box("screen", false, 0, 0, 640, 480);
			box("bubble", false, 18, 14, 604, 54);
			text("Download Play BIOS check", true, 22, 38, 28, p.ink);
			box("pick", true, 180, 210, 280, 68);
			float ow = text("OK", true, 24, 0, 0, p.onPick, false, 0, true);
			text("OK", true, 24, 320 - ow / 2.0f, 231, p.onPick);
			float bw = faceWidth("B", "Back");
			face("B", "Back", 18, bw);
			float aw = faceWidth("A", "OK");
			face("A", "OK", 622 - aw, aw);
			be->endScreen();
			return;
		}

		auto rowLabel = [](int r) -> const char*
		{
			switch (r)
			{
			case MP_HOST_MC: return "Host Multi-Card";
			case MP_HOST_DLP: return "Host Download Play";
			case MP_JOIN_MC: return "Join Multi-Card";
			case MP_JOIN_DLP: return "Join Download Play";
			case MP_PLAYERS: return "Max players";
			default: return "";
			}
		};
		auto rowValue = [&](int r) -> std::string
		{
			switch (r)
			{
			case MP_HOST_MC: return mpIp.empty() ? "No Wi-Fi" : mpIp;
			case MP_HOST_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				return mpIp.empty() ? "No Wi-Fi" : mpIp;
			case MP_JOIN_MC:
				return mpMcIpIdx < (int)mpRecentIps.size() ? mpRecentIps[mpMcIpIdx] : "Enter IP...";
			case MP_JOIN_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				if (mpDlpIpIdx == 0) return "Auto find";
				return mpDlpIpIdx <= (int)mpRecentIps.size() ? mpRecentIps[mpDlpIpIdx - 1] : "Enter IP...";
			case MP_PLAYERS:
				return std::to_string(MP_PLAYER_COUNTS[mpPlayersIdx]) + " players";
			default: return "";
			}
		};
		auto rowHelp = [&](int r) -> std::string
		{
			if (!message.empty()) return message;
			switch (r)
			{
			case MP_HOST_MC:
				return mpIp.empty()
					? "Connect both handhelds to the same Wi-Fi network in Settings > Network to host."
					: "Starts this game as a LAN host on " + mpIp + " (UDP 7063-7065). Share this IP with other players, then open the game's Wireless Multi-Card menu. Works with both TF1 and SD2 ROMs.";
			case MP_HOST_DLP:
				return !mpBiosMissing.empty()
					? "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details."
					: "Starts this game as a LAN host on " + mpIp + " for DS Download Play. Open Single-Card / Download Play inside the game while guests choose Join Download Play.";
			case MP_JOIN_MC:
				return "Joins a Multi-Card host running the same game. Use Left/Right to pick a recent host IP or Enter IP..., press Y to type a new IP, or A to launch.";
			case MP_JOIN_DLP:
				return !mpBiosMissing.empty()
					? "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details."
					: "Boots the real Nintendo DS menu (@firmware, empty cart slot) to receive a Download Play game from any host. Pick Auto find, a recent host IP, or Enter IP..., then tap DS Download Play.";
			case MP_PLAYERS:
				return "Maximum consoles allowed in a hosted LAN session (2, 3, 4, or 8). Applies to Host Multi-Card and Host Download Play.";
			default: return "";
			}
		};

		beginScreen(0);
		box("screen", false, 0, 0, 640, 480);
		box("hero", false, 18, 20, 604, 436);
		icon("nds", 50, HEAD_ICON_Y, 3);
		text("DS Multiplayer", true, 17, 170, HEAD_SECTION_Y, p.muted, true, 1.4f);
		{
			AsNamed named(*this);
			textFit(pgTitle, true, 30, 170, HEAD_LABEL_Y, 420, p.ink, true);
		}
		const std::string ipLine = mpIp.empty() ? "Wi-Fi not connected" : "Your IP: " + mpIp;
		textFit(ipLine, true, 22, 170, HEAD_VALUE_Y, 420, mpIp.empty() ? warnCol : p.accent, true);
		float helpTop = HELP_TOP;
		if (!pgPath.empty())
		{
			const bool onSd2 = pgPath.rfind("/run/sd2/", 0) == 0;
			std::string src = std::string(onSd2 ? "SD2  " : "TF1  ") + baseName(pgRom);
			AsNamed named(*this);
			textFit(src, false, 17, HELP_X, HELP_TOP, HELP_W, p.muted, true);
			helpTop += 30;
		}
		helpText(rowHelp(mpRow), helpTop, HELP_BOTTOM, !message.empty() ? warnCol : p.muted);
		be->endScreen();

		beginScreen(1);
		box("screen", false, 0, 0, 640, 480);
		box("bubble", false, 18, 14, 604, 54);
		text("Multiplayer", true, 22, 38, 28, p.ink);
		for (int r = 0; r < MP_COUNT; r++)
		{
			const bool on = r == mpRow;
			const float y = 82 + r * 64;
			box(on ? "pick" : "slot", on, 18, y, 604, 56);
			Color c = on ? p.onPick : p.muted;
			const float lw = text(rowLabel(r), true, 20, 38, y + 16, c);
			const bool arrows = r == MP_PLAYERS
				|| (r == MP_JOIN_MC && !mpRecentIps.empty())
				|| (r == MP_JOIN_DLP && mpBiosMissing.empty());
			const float room = (arrows ? 556.0f - std::round(13 / 2.0f + 1) - 2 : 586.0f) - (38 + lw + 16);
			const std::string v = fit(rowValue(r), true, 19, std::max(60.0f, std::min(arrows ? 360.0f : 380.0f, room)));
			const float vw = text(v, true, 19, 0, 0, p.ink, false, 0, true);
			if (!arrows)
			{
				text(v, true, 19, 586 - vw, y + 17, c);
				continue;
			}
			arrow(true, 576, y + 21, c);
			text(v, true, 19, 566 - vw, y + 17, c);
			arrow(false, 556 - vw - 2 - std::round(13 / 2.0f + 1), y + 21, c);
		}
		const float bw = faceWidth("B", "Back");
		face("B", "Back", 18, bw);
		if (mpRow == MP_JOIN_MC || (mpRow == MP_JOIN_DLP && mpBiosMissing.empty()))
		{
			const float yw = faceWidth("Y", "Type IP");
			face("Y", "Type IP", 320 - yw / 2.0f, yw);
		}
		const char* act = mpRow == MP_PLAYERS ? "Change"
			: (mpRow == MP_HOST_DLP || mpRow == MP_JOIN_DLP) && !mpBiosMissing.empty() ? "Details"
			: (mpRow == MP_JOIN_MC && mpMcIpIdx >= (int)mpRecentIps.size())
				|| (mpRow == MP_JOIN_DLP && mpDlpIpIdx > (int)mpRecentIps.size()) ? "Type IP"
			: mpRow == MP_HOST_MC || mpRow == MP_HOST_DLP ? "Host" : "Join";
		const float aw = faceWidth("A", act);
		face("A", act, 622 - aw, aw);
		be->endScreen();
	}
}
