// banana-ui: Nintendo DS Multiplayer page (settings_mp.cpp), opened from a DS game's page (X in the library).
// Supports three selectable transports:
//   0. Wi-Fi LAN      — normal home/router Wi-Fi (Host shows IP, Join picks recent or typed IP)
//   1. Car Hotspot    — routerless 2.4 GHz Wi-Fi AP via mp-hotspot (hostapd + udhcpd, 10.42.0.1)
//   2. USB-C Direct   — wired point-to-point USB networking via mp-usb (strictly separates USB Host [5V VBUS ON]
//                       from USB Guest [Peripheral/g_ether ONLY, VBUS OFF] so both handhelds never drive 5V)
// Launches pixelado-core-bananads via /data/banana/mp/run-nds-mp (or /usr/libexec/banana/run-nds-mp)
// without touching stock single-player BananaDS or SuperDrastic.
#include "settings.h"
#include "settings_draw.h"
#include "lang.h"
#include "get_list.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using rnds::Color;

namespace banana
{
	namespace
	{
		enum MpTransport { TR_WIFI = 0, TR_HOTSPOT = 1, TR_USB = 2, TR_COUNT = 3 };
		enum MpRow { MP_TRANSPORT, MP_HOST_MC, MP_HOST_DLP, MP_JOIN_MC, MP_JOIN_DLP, MP_PLAYERS, MP_STOP_LINK, MP_MAX_ROWS };
		static const int MP_VIS = 5;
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

		std::string localIpv4(bool preferUsb = false)
		{
			struct ifaddrs* ifs = nullptr;
			if (getifaddrs(&ifs) != 0 || !ifs) return "";
			std::string wlan, usb, other;
			for (struct ifaddrs* i = ifs; i; i = i->ifa_next)
			{
				if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
				if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
				char buf[INET_ADDRSTRLEN] = {};
				const auto* sin = reinterpret_cast<const struct sockaddr_in*>(i->ifa_addr);
				if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;
				std::string name = i->ifa_name ? i->ifa_name : "";
				if (name == "wlan0") wlan = buf;
				else if (name.rfind("usb", 0) == 0) usb = buf;
				else if (other.empty()) other = buf;
			}
			freeifaddrs(ifs);
			if (preferUsb && !usb.empty()) return usb;
			if (!wlan.empty()) return wlan;
			if (!usb.empty()) return usb;
			return other;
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

		std::string findHelper(const char* name)
		{
			std::string p1 = std::string("/data/banana/mp/") + name;
			if (access(p1.c_str(), F_OK) == 0) return p1;
			std::string p2 = std::string("/usr/libexec/banana/") + name;
			if (access(p2.c_str(), F_OK) == 0) return p2;
			return "";
		}

		int runHelper(const char* name, const char* arg, std::string& out)
		{
			out.clear();
			std::string path = findHelper(name);
			if (path.empty())
			{
				out = std::string(name) + " helper script not found";
				return 127;
			}
			std::string cmd = "/bin/sh \"" + path + "\" " + arg + " 2>&1";
			FILE* fp = popen(cmd.c_str(), "r");
			if (!fp)
			{
				out = std::string("could not start ") + name;
				return 126;
			}
			char buf[256];
			while (fgets(buf, sizeof(buf), fp)) out += buf;
			int st = pclose(fp);
			out = trimStr(out);
			if (WIFEXITED(st)) return WEXITSTATUS(st);
			return 1;
		}

		std::string subnetPrefix(const std::string& ip)
		{
			size_t dot = ip.rfind('.');
			return dot != std::string::npos ? ip.substr(0, dot + 1) : "";
		}

		const char* transportName(int tr)
		{
			switch (tr)
			{
			case TR_WIFI: return "Wi-Fi LAN";
			case TR_HOTSPOT: return "Car Hotspot";
			case TR_USB: return "USB-C Direct";
			default: return "Wi-Fi LAN";
			}
		}

		bool stateActive(const std::string& st)
		{
			return !st.empty() && st != "off";
		}
	}

	void Settings::mpRefresh()
	{
		mpIp = localIpv4(mpTransport == TR_USB);
		mpBiosMissing = missingBiosFiles();

		std::string out;
		mpHotspotAvail = (runHelper("mp-hotspot", "available", out) == 0);
		if (runHelper("mp-hotspot", "status", out) == 0 && !out.empty()) mpHotspotState = out;
		else mpHotspotState = "off";

		mpUsbFull = (runHelper("mp-usb", "available", out) == 0);
		if (runHelper("mp-usb", "status", out) == 0 && !out.empty()) mpUsbState = out;
		else mpUsbState = "off";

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

		const int nRows = (stateActive(mpHotspotState) || stateActive(mpUsbState)) ? MP_MAX_ROWS : MP_STOP_LINK;
		if (mpRow >= nRows) mpRow = nRows - 1;
		if (mpRow < mpTop) mpTop = mpRow;
		if (mpRow >= mpTop + MP_VIS) mpTop = mpRow - MP_VIS + 1;
	}

	void Settings::openMultiplayer()
	{
		mpRow = 0;
		mpTop = 0;
		mpBiosWarn = false;
		mpPendingDlp = false;
		message.clear();
		mpRefresh();
		// Auto-select transport matching any already-active link so switching games stays effortless.
		if (stateActive(mpHotspotState)) mpTransport = TR_HOTSPOT;
		else if (stateActive(mpUsbState)) mpTransport = TR_USB;
		page = MULTIPLAYER;
	}

	Settings::Result Settings::mpStartSession(const std::string& wifiLocal, bool firmwareBoot, bool skipNetCheck)
	{
		mpRefresh();
		if (!skipNetCheck && mpIp.empty())
		{
			message = "Wi-Fi is not connected: connect in Settings > Network or switch Transport to Car Hotspot / USB-C Direct.";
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
		const bool linkOn = stateActive(mpHotspotState) || stateActive(mpUsbState);
		const int nRows = linkOn ? MP_MAX_ROWS : MP_STOP_LINK;
		const int mcN = (int)mpRecentIps.size() + 1;
		const int dlpN = (int)mpRecentIps.size() + 2;

		auto clampScroll = [&]()
		{
			if (mpRow < mpTop) mpTop = mpRow;
			if (mpRow >= mpTop + MP_VIS) mpTop = mpRow - MP_VIS + 1;
			if (mpTop < 0) mpTop = 0;
		};

		auto launchHost = [&](bool dlp) -> Settings::Result
		{
			if (dlp && !mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
			if (mpTransport == TR_WIFI)
				return mpStartSession("host", false);
			if (mpTransport == TR_HOTSPOT)
			{
				std::string out;
				if (mpHotspotState.rfind("host ", 0) != 0)
				{
					if (!mpHotspotAvail)
					{
						message = "Car Hotspot needs hostapd + udhcpd in /data/banana/mp/bin/ (or Track B custom rootfs).";
						return MOVED;
					}
					if (runHelper("mp-hotspot", "host-up", out) != 0)
					{
						message = out.empty() ? "Failed to start Car Hotspot AP." : out;
						mpRefresh();
						return MOVED;
					}
				}
				return mpStartSession("host", false, true);
			}
			if (mpTransport == TR_USB)
			{
				// Strictly USB Host (5V VBUS ON, no gadget). Peer must run USB Guest (Peripheral only).
				std::string out;
				if (mpUsbState.rfind("host ", 0) != 0)
				{
					if (runHelper("mp-usb", "host-up", out) != 0)
					{
						message = out.empty() ? "USB Host wait timed out: start Join (USB Guest) on the other handheld first." : out;
						mpRefresh();
						return MOVED;
					}
				}
				return mpStartSession("host", false, true);
			}
			return NONE;
		};

		auto launchJoin = [&](bool dlp) -> Settings::Result
		{
			if (dlp && !mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
			if (mpTransport == TR_HOTSPOT)
			{
				std::string out;
				if (mpHotspotState.rfind("join ", 0) != 0)
				{
					if (runHelper("mp-hotspot", "join-up", out) != 0)
					{
						message = out.empty() ? "Could not join BananaDS-MP hotspot (start Host first)." : out;
						mpRefresh();
						return MOVED;
					}
				}
				return mpStartSession("join:10.42.0.1", dlp, true);
			}
			if (mpTransport == TR_USB)
			{
				// Strictly USB Guest (Peripheral / g_ether ONLY, VBUS OFF).
				std::string out;
				if (mpUsbState.rfind("guest ", 0) != 0)
				{
					if (!mpUsbFull)
					{
						message = "USB Guest needs g_ether/cdc_ether in the kernel (flash Track B custom BananaOS image).";
						return MOVED;
					}
					if (runHelper("mp-usb", "guest-up", out) != 0)
					{
						message = out.empty() ? "Failed to start USB Guest peripheral gadget." : out;
						mpRefresh();
						return MOVED;
					}
				}
				return mpStartSession("join:10.42.1.1", dlp, true);
			}
			// Wi-Fi LAN: recent IP, Auto find (DLP), or keyboard IP entry.
			if (mpIp.empty())
			{
				message = "Wi-Fi is not connected: connect in Settings > Network or switch Transport to Car Hotspot / USB-C Direct.";
				return MOVED;
			}
			if (!dlp)
			{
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
			else
			{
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
		};

		switch (k)
		{
		case Key::UP: case Key::DOWN:
			message.clear();
			mpRow = (mpRow + (k == Key::UP ? nRows - 1 : 1)) % nRows;
			clampScroll();
			return MOVED;
		case Key::LEFT: case Key::RIGHT:
		{
			const int d = k == Key::LEFT ? -1 : 1;
			message.clear();
			if (mpRow == MP_TRANSPORT)
			{
				mpTransport = (mpTransport + d + TR_COUNT) % TR_COUNT;
				mpIp = localIpv4(mpTransport == TR_USB);
				return MOVED;
			}
			if (mpRow == MP_PLAYERS) { mpPlayersIdx = (mpPlayersIdx + d + MP_PLAYER_NUM) % MP_PLAYER_NUM; return MOVED; }
			if (mpTransport == TR_WIFI && mpRow == MP_JOIN_MC) { mpMcIpIdx = (mpMcIpIdx + d + mcN) % mcN; return MOVED; }
			if (mpTransport == TR_WIFI && mpRow == MP_JOIN_DLP) { mpDlpIpIdx = (mpDlpIpIdx + d + dlpN) % dlpN; return MOVED; }
			return NONE;
		}
		case Key::Y:
		{
			if (mpTransport != TR_WIFI || (mpRow != MP_JOIN_MC && mpRow != MP_JOIN_DLP)) return NONE;
			mpRefresh();
			if (mpRow == MP_JOIN_DLP && !mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
			if (mpIp.empty()) { message = "Wi-Fi is not connected: connect in Settings > Network first."; return MOVED; }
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
			if (mpRow == MP_TRANSPORT)
			{
				mpTransport = (mpTransport + 1) % TR_COUNT;
				mpIp = localIpv4(mpTransport == TR_USB);
				return MOVED;
			}
			if (mpRow == MP_PLAYERS)
			{
				mpPlayersIdx = (mpPlayersIdx + 1) % MP_PLAYER_NUM;
				return MOVED;
			}
			if (mpRow == MP_HOST_MC) return launchHost(false);
			if (mpRow == MP_HOST_DLP) return launchHost(true);
			if (mpRow == MP_JOIN_MC) return launchJoin(false);
			if (mpRow == MP_JOIN_DLP) return launchJoin(true);
			if (mpRow == MP_STOP_LINK)
			{
				std::string out;
				if (stateActive(mpHotspotState)) runHelper("mp-hotspot", "down", out);
				if (stateActive(mpUsbState)) runHelper("mp-usb", "down", out);
				mpRefresh();
				message = "Direct link stopped; normal Wi-Fi restored.";
				return MOVED;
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
			if (mpTransport == TR_WIFI && (mpRow == MP_JOIN_MC || mpRow == MP_JOIN_DLP) && downX >= 220 && downX <= 420)
				return pressMultiplayer(Key::Y);
			return pressMultiplayer(downX < 320 ? Key::B : Key::A);
		}
		const bool linkOn = stateActive(mpHotspotState) || stateActive(mpUsbState);
		const int nRows = linkOn ? MP_MAX_ROWS : MP_STOP_LINK;
		for (int i = 0; i < MP_VIS && mpTop + i < nRows; i++)
		{
			const int r = mpTop + i;
			const float ry = 82 + i * 64;
			if (downY < ry || downY > ry + 56) continue;
			if (r != mpRow) { mpRow = r; message.clear(); return MOVED; }
			if (r == MP_TRANSPORT || r == MP_PLAYERS) return pressMultiplayer(downX < 320 ? Key::LEFT : Key::RIGHT);
			if (mpTransport == TR_WIFI && (r == MP_JOIN_MC || r == MP_JOIN_DLP) && downX >= 340 && downX <= 586)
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

		const bool linkOn = stateActive(mpHotspotState) || stateActive(mpUsbState);
		const int nRows = linkOn ? MP_MAX_ROWS : MP_STOP_LINK;

		auto rowLabel = [&](int r) -> const char*
		{
			switch (r)
			{
			case MP_TRANSPORT: return "Transport";
			case MP_HOST_MC: return mpTransport == TR_USB ? "Host Multi-Card (USB Host)" : "Host Multi-Card";
			case MP_HOST_DLP: return mpTransport == TR_USB ? "Host DLP (USB Host)" : "Host Download Play";
			case MP_JOIN_MC: return mpTransport == TR_USB ? "Join Multi-Card (USB Guest)" : "Join Multi-Card";
			case MP_JOIN_DLP: return mpTransport == TR_USB ? "Join DLP (USB Guest)" : "Join Download Play";
			case MP_PLAYERS: return "Max players";
			case MP_STOP_LINK: return stateActive(mpHotspotState) ? "Stop Hotspot / Restore Wi-Fi" : "Stop USB-C Link";
			default: return "";
			}
		};

		auto rowValue = [&](int r) -> std::string
		{
			switch (r)
			{
			case MP_TRANSPORT: return transportName(mpTransport);
			case MP_HOST_MC:
				if (mpTransport == TR_HOTSPOT)
					return mpHotspotState.rfind("host ", 0) == 0 ? "AP 10.42.0.1" : (mpHotspotAvail ? "Start AP" : "Needs hostapd");
				if (mpTransport == TR_USB)
					return mpUsbState.rfind("host ", 0) == 0 ? "10.42.1.1" : "5V VBUS ON";
				return mpIp.empty() ? "No Wi-Fi" : mpIp;
			case MP_HOST_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				if (mpTransport == TR_HOTSPOT)
					return mpHotspotState.rfind("host ", 0) == 0 ? "AP 10.42.0.1" : (mpHotspotAvail ? "Start AP" : "Needs hostapd");
				if (mpTransport == TR_USB)
					return mpUsbState.rfind("host ", 0) == 0 ? "10.42.1.1" : "5V VBUS ON";
				return mpIp.empty() ? "No Wi-Fi" : mpIp;
			case MP_JOIN_MC:
				if (mpTransport == TR_HOTSPOT) return "Auto (BananaDS-MP)";
				if (mpTransport == TR_USB) return mpUsbFull ? "Peripheral (No VBUS)" : "Track B kernel";
				return mpMcIpIdx < (int)mpRecentIps.size() ? mpRecentIps[mpMcIpIdx] : "Enter IP...";
			case MP_JOIN_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				if (mpTransport == TR_HOTSPOT) return "Auto (BananaDS-MP)";
				if (mpTransport == TR_USB) return mpUsbFull ? "Peripheral (No VBUS)" : "Track B kernel";
				if (mpDlpIpIdx == 0) return "Auto find";
				return mpDlpIpIdx <= (int)mpRecentIps.size() ? mpRecentIps[mpDlpIpIdx - 1] : "Enter IP...";
			case MP_PLAYERS:
				return std::to_string(MP_PLAYER_COUNTS[mpPlayersIdx]) + " players";
			case MP_STOP_LINK:
				return stateActive(mpHotspotState) ? "Active" : "Connected";
			default: return "";
			}
		};

		auto rowHelp = [&](int r) -> std::string
		{
			if (!message.empty()) return message;
			switch (r)
			{
			case MP_TRANSPORT:
				if (mpTransport == TR_WIFI)
					return "Wi-Fi LAN: both handhelds connect to the same router or phone hotspot. Fast-forward is locked and menu pause syncs automatically.";
				if (mpTransport == TR_HOTSPOT)
					return "Car Hotspot (routerless): Host creates a 2.4 GHz WPA2 hotspot (BananaDS-MP on 10.42.0.1) via hostapd + udhcpd; Guest auto-connects with zero IP typing.";
				return "USB-C Direct: wired sub-1ms link (10.42.1.1 <-> 10.42.1.2). IMPORTANT: pick Join (USB Guest, VBUS OFF) on one handheld FIRST, then Host (USB Host, 5V VBUS ON) on the other.";
			case MP_HOST_MC:
				if (mpTransport == TR_HOTSPOT)
					return "Starts AP 'BananaDS-MP' (10.42.0.1) and hosts this game. Guests choose Car Hotspot > Join Multi-Card.";
				if (mpTransport == TR_USB)
					return "USB HOST (5V VBUS ON): ONLY choose Host on ONE handheld! Start Join (USB Guest) on the other handheld first, connect the USB-C cable, then press A here.";
				return mpIp.empty()
					? "Connect both handhelds to the same Wi-Fi network in Settings > Network, or switch Transport to Car Hotspot / USB-C Direct."
					: "Hosts this game on " + mpIp + " (UDP 7063-7065). Share this IP with peers, then open Wireless Multi-Card inside the game.";
			case MP_HOST_DLP:
				if (!mpBiosMissing.empty())
					return "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details.";
				if (mpTransport == TR_HOTSPOT)
					return "Starts AP 'BananaDS-MP' (10.42.0.1) and hosts DS Download Play. Guests choose Car Hotspot > Join Download Play.";
				if (mpTransport == TR_USB)
					return "USB HOST (5V VBUS ON): ONLY choose Host on ONE handheld! Start Join Download Play (USB Guest) on the peer first, then press A here.";
				return "Hosts DS Download Play on " + mpIp + ". Open Single-Card / Download Play inside the game while guests choose Join Download Play.";
			case MP_JOIN_MC:
				if (mpTransport == TR_HOTSPOT)
					return "Joins the host's 'BananaDS-MP' hotspot automatically via DHCP and connects to 10.42.0.1 (start Host first).";
				if (mpTransport == TR_USB)
					return "USB GUEST (Peripheral / g_ether ONLY, VBUS OFF): safe to start FIRST before the Host enables 5V VBUS. Connects automatically to 10.42.1.1.";
				return "Joins a Multi-Card host on Wi-Fi LAN. Use Left/Right for recent IPs, Y to type a new IP, or A to launch.";
			case MP_JOIN_DLP:
				if (!mpBiosMissing.empty())
					return "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details.";
				if (mpTransport == TR_HOTSPOT)
					return "Connects to 'BananaDS-MP' and boots the real DS menu (@firmware) joined to 10.42.0.1, then tap DS Download Play.";
				if (mpTransport == TR_USB)
					return "USB GUEST (Peripheral ONLY, VBUS OFF): boots the real DS menu (@firmware) over USB-C and connects to 10.42.1.1. Start this BEFORE Host.";
				return "Boots the real DS menu (@firmware, empty cart slot) to receive Download Play. Pick Auto find, a recent IP, or Enter IP....";
			case MP_PLAYERS:
				return "Maximum consoles allowed in a hosted LAN session (2, 3, 4, or 8). Applies to Host Multi-Card and Host Download Play.";
			case MP_STOP_LINK:
				return "Stops the active Car Hotspot or USB-C Direct link and restores your normal BananaOS Wi-Fi connection.";
			default: return "";
			}
		};

		std::string statusLine;
		Color statusCol = p.accent;
		if (mpTransport == TR_HOTSPOT)
		{
			if (mpHotspotState.rfind("host ", 0) == 0) statusLine = "Hotspot AP active: 10.42.0.1 (BananaDS-MP)";
			else if (mpHotspotState.rfind("join ", 0) == 0) statusLine = "Joined Hotspot: " + mpIp;
			else { statusLine = mpHotspotAvail ? "Car Hotspot ready (no router needed)" : "Car Hotspot: missing hostapd/udhcpd"; statusCol = mpHotspotAvail ? p.accent : warnCol; }
		}
		else if (mpTransport == TR_USB)
		{
			if (mpUsbState.rfind("host ", 0) == 0) statusLine = "USB Host active (5V VBUS ON): 10.42.1.1";
			else if (mpUsbState.rfind("guest ", 0) == 0) statusLine = "USB Guest active (No VBUS): 10.42.1.2";
			else { statusLine = mpUsbFull ? "USB-C Direct ready (Host vs Guest)" : "USB Host ready; Guest needs Track B kernel"; statusCol = mpUsbFull ? p.accent : warnCol; }
		}
		else
		{
			statusLine = mpIp.empty() ? "Wi-Fi not connected" : "Your IP: " + mpIp;
			if (mpIp.empty()) statusCol = warnCol;
		}

		beginScreen(0);
		box("screen", false, 0, 0, 640, 480);
		box("hero", false, 18, 20, 604, 436);
		icon("nds", 50, HEAD_ICON_Y, 3);
		text("DS Multiplayer", true, 17, 170, HEAD_SECTION_Y, p.muted, true, 1.4f);
		{
			AsNamed named(*this);
			textFit(pgTitle, true, 30, 170, HEAD_LABEL_Y, 420, p.ink, true);
		}
		textFit(statusLine, true, 21, 170, HEAD_VALUE_Y, 420, statusCol, true);
		float helpTop = HELP_TOP;
		if (!pgPath.empty())
		{
			const bool onSd2 = pgPath.rfind("/run/sd2/", 0) == 0;
			std::string src = std::string(onSd2 ? "SD2  " : "TF1  ") + baseName(pgRom) + "  [" + transportName(mpTransport) + "]";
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
		for (int i = 0; i < MP_VIS && mpTop + i < nRows; i++)
		{
			const int r = mpTop + i;
			const bool on = r == mpRow;
			const float y = 82 + i * 64;
			box(on ? "pick" : "slot", on, 18, y, 604, 56);
			Color c = on ? p.onPick : p.muted;
			const float lw = text(rowLabel(r), true, 20, 38, y + 16, c);
			const bool arrows = r == MP_TRANSPORT || r == MP_PLAYERS
				|| (mpTransport == TR_WIFI && r == MP_JOIN_MC && !mpRecentIps.empty())
				|| (mpTransport == TR_WIFI && r == MP_JOIN_DLP && mpBiosMissing.empty());
			const float room = (arrows ? 556.0f - std::round(13 / 2.0f + 1) - 2 : 586.0f) - (38 + lw + 16);
			const std::string v = fit(rowValue(r), true, 19, std::max(60.0f, std::min(arrows ? 340.0f : 360.0f, room)));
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
		if (mpTransport == TR_WIFI && (mpRow == MP_JOIN_MC || (mpRow == MP_JOIN_DLP && mpBiosMissing.empty())))
		{
			const float yw = faceWidth("Y", "Type IP");
			face("Y", "Type IP", 320 - yw / 2.0f, yw);
		}
		const char* act = (mpRow == MP_TRANSPORT || mpRow == MP_PLAYERS) ? "Change"
			: mpRow == MP_STOP_LINK ? "Stop"
			: (mpRow == MP_HOST_DLP || mpRow == MP_JOIN_DLP) && !mpBiosMissing.empty() ? "Details"
			: mpTransport == TR_WIFI && ((mpRow == MP_JOIN_MC && mpMcIpIdx >= (int)mpRecentIps.size())
				|| (mpRow == MP_JOIN_DLP && mpDlpIpIdx > (int)mpRecentIps.size())) ? "Type IP"
			: (mpRow == MP_HOST_MC || mpRow == MP_HOST_DLP) ? "Host" : "Join";
		const float aw = faceWidth("A", act);
		face("A", act, 622 - aw, aw);
		be->endScreen();
	}
}
