// banana-ui: Nintendo DS Multiplayer page (settings_mp.cpp), opened from a DS game's page (X in the library).
// Supports three selectable transports:
//   0. Wi-Fi LAN      — normal home/router Wi-Fi (Host shows IP, Join picks recent or typed IP)
//   1. Car Hotspot    — routerless 5 GHz (2.4 GHz auto-fallback) Wi-Fi AP via mp-hotspot
//                       (hostapd + udhcpd, 10.42.0.1) + async waiting modal with live progress
//   2. USB Cable      — foolproof one-button USB-C Direct link via mp-usb auto-up (automatic Host/Guest
//                       detection from OTG [Green] vs DC/USB [Blue] ports + button-mash-proof waiting modal)
// Launches pixelado-core-bananads via /data/banana/mp/run-nds-mp (or /usr/libexec/banana/run-nds-mp)
// without touching stock single-player BananaDS or SuperDrastic.
#include "settings.h"
#include "settings_draw.h"
#include "lang.h"
#include "get_list.h"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <functional>
#include <ifaddrs.h>
#include <mutex>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>

using rnds::Color;

namespace banana
{
	namespace
	{
		enum MpTransport { TR_WIFI = 0, TR_HOTSPOT = 1, TR_USB = 2, TR_COUNT = 3 };
		enum MpRow
		{
			MP_TRANSPORT,
			MP_USB_AUTO,
			MP_USB_DLP,
			MP_HOST_MC,
			MP_HOST_DLP,
			MP_JOIN_MC,
			MP_JOIN_DLP,
			MP_PLAYERS,
			MP_STOP_LINK
		};
		static const int MP_VIS = 5;
		static const int MP_PLAYER_COUNTS[] = { 2, 3, 4, 8 };
		static const int MP_PLAYER_NUM = 4;
		static const size_t MP_RECENT_MAX = 5;
		static constexpr double USB_HINT_DELAY_MS = 6000.0;
		static constexpr double MP_HOLD_CANCEL_MS = 1000.0;
		static constexpr double MP_LAUNCH_BANNER_MS = 450.0;
		static constexpr int USB_AUTO_TIMEOUT_S = 60;
		static constexpr int HOTSPOT_HOST_TIMEOUT_S = 15;
		static constexpr int HOTSPOT_JOIN_TIMEOUT_S = 60;
		static constexpr int HOTSPOT_AUTO_TIMEOUT_S = 60;

		double mpNowMs()
		{
			timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
		}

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

		std::string firstNonEmptyLine(const std::string& s)
		{
			std::istringstream in(s);
			std::string ln;
			while (std::getline(in, ln))
			{
				ln = trimStr(ln);
				if (!ln.empty()) return ln;
			}
			return "";
		}

		std::string lastErrorLine(const std::string& s)
		{
			std::istringstream in(s);
			std::string ln, last;
			while (std::getline(in, ln))
			{
				ln = trimStr(ln);
				if (!ln.empty() && ln.rfind("PROGRESS:", 0) != 0) last = ln;
			}
			return last;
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
			return access("/usr/bin/pixelado-core-bananads", F_OK) == 0
				|| access("/data/banana/mp/pixelado-core-bananads", F_OK) == 0
				|| access("/data/store/apps/pixelado-party/cores/ds/pixelado-core-bananads", F_OK) == 0;
		}

		std::string mpRunCommand()
		{
			if (access("/usr/libexec/banana/run-nds-mp", F_OK) == 0)
				return "/usr/libexec/banana/run-nds-mp %ROM%";
			if (access("/data/banana/mp/run-nds-mp", F_OK) == 0)
				return "/bin/sh /data/banana/mp/run-nds-mp %ROM%";
			return "/usr/libexec/banana/run-nds-mp %ROM%";
		}

		std::string findHelper(const char* name)
		{
			std::string p1 = std::string("/usr/libexec/banana/") + name;
			if (access(p1.c_str(), F_OK) == 0) return p1;
			std::string p2 = std::string("/data/banana/mp/") + name;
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

		void mpLogLine(const std::string& msg)
		{
			mkdir("/data/banana", 0755);
			mkdir("/data/banana/logs", 0755);
			int fd = ::open("/data/banana/logs/mp-hotspot.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
			if (fd < 0) return;
			time_t now = time(nullptr);
			struct tm tmBuf;
			char ts[32] = "-";
			if (localtime_r(&now, &tmBuf))
				strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmBuf);
			std::string line = std::string(ts) + " banana-ui: " + msg + "\n";
			ssize_t n = ::write(fd, line.data(), line.size());
			(void)n;
			::close(fd);
		}

		// Async-signal-safe write loop for child error reporting after fork().
		void safeWriteAll(int fd, const char* p, size_t len)
		{
			while (len > 0)
			{
				ssize_t n = ::write(fd, p, len);
				if (n > 0) { p += n; len -= (size_t)n; }
				else if (n < 0 && errno == EINTR) continue;
				else break;
			}
		}

		// Spawn /bin/sh <script> <arg1> [arg2] with detached stdin and separate stdout/stderr pipes.
		// Optionally streams each complete stderr line to onStderrLine as it arrives.
		int spawnAndCapture(const std::string& scriptPath, const char* arg1, const char* arg2,
			std::atomic<pid_t>* pidSlot, std::string& outStr, std::string& errStr,
			const std::function<void(const std::string&)>& onStderrLine = nullptr)
		{
			outStr.clear();
			errStr.clear();
			const char* pathC = scriptPath.c_str();
			const size_t pathLen = scriptPath.size();
			int outP[2] = { -1, -1 };
			int errP[2] = { -1, -1 };
			if (pipe2(outP, O_CLOEXEC) != 0)
			{
				int e = errno;
				errStr = "pipe2 stdout failed: " + std::system_category().message(e);
				return 126;
			}
			if (pipe2(errP, O_CLOEXEC) != 0)
			{
				int e = errno;
				::close(outP[0]); ::close(outP[1]);
				errStr = "pipe2 stderr failed: " + std::system_category().message(e);
				return 126;
			}

			pid_t pid = fork();
			if (pid < 0)
			{
				int e = errno;
				::close(outP[0]); ::close(outP[1]);
				::close(errP[0]); ::close(errP[1]);
				errStr = "fork failed: " + std::system_category().message(e);
				return 126;
			}
			if (pid == 0)
			{
				setsid();
				signal(SIGPIPE, SIG_DFL);
				int devnull = open("/dev/null", O_RDONLY);
				if (devnull >= 0)
				{
					dup2(devnull, STDIN_FILENO);
					if (devnull > 2) ::close(devnull);
				}
				dup2(outP[1], STDOUT_FILENO);
				dup2(errP[1], STDERR_FILENO);
				::close(outP[0]); ::close(outP[1]);
				::close(errP[0]); ::close(errP[1]);
				if (arg2)
					execl("/bin/sh", "sh", pathC, arg1, arg2, (char*)nullptr);
				else
					execl("/bin/sh", "sh", pathC, arg1, (char*)nullptr);
				int e = errno;
				static constexpr char kPre[] = "execl(/bin/sh, ";
				static constexpr char kMid[] = ") failed (errno=";
				static constexpr char kPost[] = ")\n";
				char num[16];
				size_t nPos = sizeof(num);
				unsigned long long ue = (e >= 0) ? (unsigned long long)e : (unsigned long long)(-(long long)e);
				if (ue == 0)
				{
					num[--nPos] = '0';
				}
				else
				{
					while (ue > 0 && nPos > 0)
					{
						num[--nPos] = (char)('0' + (ue % 10));
						ue /= 10;
					}
				}
				if (e < 0 && nPos > 0) num[--nPos] = '-';
				safeWriteAll(STDERR_FILENO, kPre, sizeof(kPre) - 1);
				safeWriteAll(STDERR_FILENO, pathC, pathLen);
				safeWriteAll(STDERR_FILENO, kMid, sizeof(kMid) - 1);
				safeWriteAll(STDERR_FILENO, num + nPos, sizeof(num) - nPos);
				safeWriteAll(STDERR_FILENO, kPost, sizeof(kPost) - 1);
				_exit(127);
			}

			::close(outP[1]);
			::close(errP[1]);
			if (pidSlot) pidSlot->store(pid);

			int fdsOpen = 2;
			struct pollfd pfds[2] = {
				{ outP[0], POLLIN, 0 },
				{ errP[0], POLLIN, 0 }
			};
			char buf[512];
			std::string errLineBuf;
			while (fdsOpen > 0)
			{
				int pr = poll(pfds, 2, 250);
				if (pr < 0)
				{
					if (errno == EINTR) continue;
					break;
				}
				if (pr == 0) continue;
				for (int i = 0; i < 2; i++)
				{
					if (pfds[i].fd < 0) continue;
					if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))
					{
						ssize_t n = read(pfds[i].fd, buf, sizeof(buf));
						if (n > 0)
						{
							if (i == 0) outStr.append(buf, (size_t)n);
							else
							{
								errStr.append(buf, (size_t)n);
								errLineBuf.append(buf, (size_t)n);
								size_t nl;
								while ((nl = errLineBuf.find('\n')) != std::string::npos)
								{
									std::string line = errLineBuf.substr(0, nl);
									errLineBuf.erase(0, nl + 1);
									if (!line.empty() && line.back() == '\r') line.pop_back();
									if (onStderrLine) onStderrLine(line);
								}
							}
						}
						else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN))
						{
							if (i == 1 && !errLineBuf.empty())
							{
								if (errLineBuf.back() == '\r') errLineBuf.pop_back();
								if (onStderrLine) onStderrLine(errLineBuf);
								errLineBuf.clear();
							}
							::close(pfds[i].fd);
							pfds[i].fd = -1;
							fdsOpen--;
						}
					}
				}
			}
			if (!errLineBuf.empty())
			{
				if (errLineBuf.back() == '\r') errLineBuf.pop_back();
				if (onStderrLine) onStderrLine(errLineBuf);
				errLineBuf.clear();
			}
			if (pfds[0].fd >= 0) ::close(pfds[0].fd);
			if (pfds[1].fd >= 0) ::close(pfds[1].fd);

			int st = 0;
			while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
			if (pidSlot) pidSlot->store(0);
			outStr = trimStr(outStr);
			errStr = trimStr(errStr);
			if (WIFEXITED(st)) return WEXITSTATUS(st);
			if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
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
			case TR_USB: return "USB Cable";
			default: return "Wi-Fi LAN";
			}
		}

		bool stateActive(const std::string& st)
		{
			return !st.empty() && st != "off";
		}

		void stopHotspotIfActive(std::string& stateOut, const char* reason)
		{
			if (stateActive(stateOut) || access("/run/banana/mp-hotspot", F_OK) == 0)
			{
				mpLogLine(std::string("stopping hotspot (reason=") + (reason ? reason : "unknown") + ", state=" + (stateOut.empty() ? "empty" : stateOut) + ")");
				std::string out;
				int rc = runHelper("mp-hotspot", "down", out);
				if (rc != 0)
					mpLogLine("mp-hotspot down failed: rc=" + std::to_string(rc) + (out.empty() ? "" : " out=" + firstNonEmptyLine(out)));
				stateOut = "off";
			}
		}

		std::vector<MpRow> visibleRows(int transport, bool linkOn, bool hasBios)
		{
			std::vector<MpRow> rows;
			rows.push_back(MP_TRANSPORT);
			if (transport == TR_USB)
			{
				rows.push_back(MP_USB_AUTO);
				if (hasBios) rows.push_back(MP_USB_DLP);
			}
			else
			{
				rows.push_back(MP_HOST_MC);
				if (hasBios) rows.push_back(MP_HOST_DLP);
				rows.push_back(MP_JOIN_MC);
				if (hasBios) rows.push_back(MP_JOIN_DLP);
				rows.push_back(MP_PLAYERS);
			}
			if (linkOn) rows.push_back(MP_STOP_LINK);
			return rows;
		}
	}

	struct Settings::MpWait
	{
		enum Mode { MODE_USB, MODE_HOTSPOT_HOST, MODE_HOTSPOT_JOIN, MODE_HOTSPOT_AUTO };
		enum State { CONNECTING, CONNECTED };
		enum Role { ROLE_NONE, ROLE_HOST, ROLE_GUEST };
		Mode mode = MODE_USB;
		State state = CONNECTING;
		Role role = ROLE_NONE;
		bool dlp = false;
		bool cancelling = false;
		bool launched = false;
		int timeoutSec = USB_AUTO_TIMEOUT_S;
		double startMs = 0;
		double connectedMs = 0;
		double bHoldStartMs = 0;
		double nextFrameMs = 0;
		std::string hostIp = "10.42.0.1";
		std::string helperPath;
		std::atomic<pid_t> childPid{ 0 };
		std::atomic<bool> jobDone{ false };
		std::atomic<bool> progressDirty{ false };
		std::mutex mu;
		std::string progressText;
		int exitCode = -1;
		std::string stdoutStr;
		std::string stderrStr;
		std::thread workerThread;
		std::thread cancelThread;

		static void touchCancelFile(Mode m)
		{
			mkdir("/run/banana", 0755);
			const char* dir = (m == MODE_USB) ? "/run/banana/mp-usb" : "/run/banana/mp-hotspot";
			const char* path = (m == MODE_USB) ? "/run/banana/mp-usb/cancel" : "/run/banana/mp-hotspot/cancel";
			mkdir(dir, 0755);
			int fd = ::open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
			if (fd >= 0) ::close(fd);
		}

		~MpWait()
		{
			if (workerThread.joinable())
			{
				if (!jobDone.load())
				{
					touchCancelFile(mode);
					pid_t p = childPid.load();
					if (p > 0) kill(p, SIGTERM);
				}
				workerThread.join();
			}
			if (cancelThread.joinable()) cancelThread.join();
			if (!launched && mode != MODE_USB && access("/run/banana/mp-hotspot", F_OK) == 0)
			{
				mpLogLine("stopping hotspot (reason=abort-wait)");
				std::string out, err;
				int rc;
				if (!helperPath.empty())
					rc = spawnAndCapture(helperPath, "down", nullptr, nullptr, out, err);
				else
					rc = runHelper("mp-hotspot", "down", out);
				if (rc != 0)
				{
					std::string summary = lastErrorLine(err);
					if (summary.empty()) summary = firstNonEmptyLine(out);
					mpLogLine("mp-hotspot down (abort-wait) failed: rc=" + std::to_string(rc) + (summary.empty() ? "" : " err=" + summary));
				}
			}
		}
	};

	bool Settings::mpWaiting() const
	{
		return mpWait != nullptr;
	}

	void Settings::mpCancelWait()
	{
		mpWait.reset();
	}

	void Settings::startMpUsbAuto(bool dlp)
	{
		// Strictly prevent duplicate spawns while a wait is already active.
		if (mpWait) return;
		if (dlp && !mpBiosMissing.empty()) { mpBiosWarn = true; return; }
		if (!hasCoreBinary())
		{
			message = "pixelado-core-bananads not found in /data/banana/mp/ or /usr/bin/.";
			return;
		}
		if (!mpUsbFull)
		{
			message = "USB Cable requires g_ether/cdc_ether in the kernel (flash Track B BananaOS image).";
			return;
		}
		const std::string helper = findHelper("mp-usb");
		if (helper.empty())
		{
			message = "mp-usb helper script not found.";
			return;
		}

		// Clear any stale cancel flag before starting a fresh auto-up session.
		unlink("/run/banana/mp-usb/cancel");
		message.clear();

		auto w = std::make_shared<MpWait>();
		w->mode = MpWait::MODE_USB;
		w->dlp = dlp;
		w->timeoutSec = USB_AUTO_TIMEOUT_S;
		w->helperPath = helper;
		w->startMs = mpNowMs();
		w->nextFrameMs = w->startMs + 50.0;
		MpWait* wp = w.get();
		auto wake = wakeHost;
		w->workerThread = std::thread([wp, wake]()
		{
			std::string out, err;
			const std::string timeoutArg = std::to_string(wp->timeoutSec);
			int rc = spawnAndCapture(wp->helperPath, "auto-up", timeoutArg.c_str(), &wp->childPid, out, err);
			{
				std::lock_guard<std::mutex> l(wp->mu);
				wp->exitCode = rc;
				wp->stdoutStr = std::move(out);
				wp->stderrStr = std::move(err);
			}
			wp->jobDone.store(true);
			if (wake) wake();
		});
		mpWait = std::move(w);
	}

	void Settings::startMpHotspot(bool isHost, bool dlp)
	{
		mpLogLine(std::string("startMpHotspot(isHost=") + (isHost ? "true" : "false") + ", dlp=" + (dlp ? "true" : "false") + ")");
		// Strictly prevent duplicate spawns while a wait is already active.
		if (mpWait)
		{
			mpLogLine("startMpHotspot abort: mpWait already active");
			return;
		}
		if (dlp && !mpBiosMissing.empty())
		{
			mpLogLine("startMpHotspot abort: mpBiosMissing (" + mpBiosMissing + ")");
			mpBiosWarn = true;
			return;
		}
		if (!hasCoreBinary())
		{
			mpLogLine("startMpHotspot abort: pixelado-core-bananads not found");
			message = "pixelado-core-bananads not found in /data/banana/mp/ or /usr/bin/.";
			return;
		}
		if (isHost && !mpHotspotAvail)
		{
			mpLogLine("startMpHotspot abort: !mpHotspotAvail");
			message = "Car Hotspot needs hostapd + udhcpd in /usr/sbin or /data/banana/mp/bin/.";
			return;
		}
		const std::string helper = findHelper("mp-hotspot");
		if (helper.empty())
		{
			mpLogLine("startMpHotspot abort: helper.empty()");
			message = "mp-hotspot helper script not found.";
			return;
		}

		// Clear any stale cancel flag before starting a fresh hotspot session.
		unlink("/run/banana/mp-hotspot/cancel");
		message.clear();

		auto w = std::make_shared<MpWait>();
		w->mode = isHost ? MpWait::MODE_HOTSPOT_HOST : MpWait::MODE_HOTSPOT_JOIN;
		w->dlp = dlp;
		w->timeoutSec = isHost ? HOTSPOT_HOST_TIMEOUT_S : HOTSPOT_JOIN_TIMEOUT_S;
		w->helperPath = helper;
		w->startMs = mpNowMs();
		w->nextFrameMs = w->startMs + 50.0;
		w->progressText = isHost ? "Starting 5 GHz Car Hotspot..." : "Searching for BananaDS-MP...";
		MpWait* wp = w.get();
		auto wake = wakeHost;
		w->workerThread = std::thread([wp, isHost, wake]()
		{
			std::string out, err;
			const std::string timeoutArg = std::to_string(wp->timeoutSec);
			const char* arg1 = isHost ? "host-up" : "join-up";
			const char* arg2 = isHost ? nullptr : timeoutArg.c_str();
			mpLogLine(std::string("mp-hotspot worker invoke: ") + wp->helperPath + " " + arg1 + (arg2 ? (std::string(" ") + arg2) : ""));
			auto onLine = [wp, wake](const std::string& line)
			{
				if (line.rfind("PROGRESS:", 0) == 0)
				{
					std::string msg = trimStr(line.substr(9));
					if (!msg.empty())
					{
						{
							std::lock_guard<std::mutex> l(wp->mu);
							wp->progressText = std::move(msg);
						}
						wp->progressDirty.store(true);
						if (wake) wake();
					}
				}
			};
			int rc = spawnAndCapture(wp->helperPath, arg1, arg2, &wp->childPid, out, err, onLine);
			if (rc != 0)
			{
				std::string summary = lastErrorLine(err);
				if (summary.empty()) summary = firstNonEmptyLine(out);
				mpLogLine("mp-hotspot worker failed: arg1=" + std::string(arg1) + " rc=" + std::to_string(rc) + (summary.empty() ? "" : " err=" + summary));
			}
			{
				std::lock_guard<std::mutex> l(wp->mu);
				wp->exitCode = rc;
				wp->stdoutStr = std::move(out);
				wp->stderrStr = std::move(err);
			}
			wp->jobDone.store(true);
			if (wake) wake();
		});
		mpWait = std::move(w);
	}

	Settings::Result Settings::launchMpWirelessAuto()
	{
		mpPendingLaunch = false;
		message.clear();
		mpRefresh();
		if (mpHotspotState.rfind("host ", 0) == 0)
		{
			mpLogLine("wireless auto fast-path: already active (" + mpHotspotState + ")");
			return mpStartSession("host", false, true);
		}
		if (mpHotspotState.rfind("join ", 0) == 0 && mpHotspotState.rfind("join ?", 0) != 0)
		{
			mpLogLine("wireless auto fast-path: already active (" + mpHotspotState + ")");
			return mpStartSession("join:10.42.0.1", false, true);
		}
		startMpHotspotAuto();
		return MOVED;
	}

	Settings::Result Settings::launchMpWiredAuto()
	{
		mpPendingLaunch = false;
		message.clear();
		mpRefresh();
		startMpUsbAuto(false);
		return MOVED;
	}

	void Settings::startMpHotspotAuto()
	{
		mpLogLine("startMpHotspotAuto()");
		// Strictly prevent duplicate spawns while a wait is already active.
		if (mpWait)
		{
			mpLogLine("startMpHotspotAuto abort: mpWait already active");
			return;
		}
		if (!hasCoreBinary())
		{
			mpLogLine("startMpHotspotAuto abort: pixelado-core-bananads not found");
			message = "pixelado-core-bananads not found in /data/banana/mp/ or /usr/bin/.";
			return;
		}
		if (!mpHotspotAvail)
		{
			mpLogLine("startMpHotspotAuto abort: !mpHotspotAvail");
			message = "Wireless multiplayer needs hostapd + udhcpd in /usr/sbin or /data/banana/mp/bin/.";
			return;
		}
		const std::string helper = findHelper("mp-hotspot");
		if (helper.empty())
		{
			mpLogLine("startMpHotspotAuto abort: helper.empty()");
			message = "mp-hotspot helper script not found.";
			return;
		}

		// Clear any stale cancel flag before starting a fresh auto hotspot session.
		unlink("/run/banana/mp-hotspot/cancel");
		message.clear();

		auto w = std::make_shared<MpWait>();
		w->mode = MpWait::MODE_HOTSPOT_AUTO;
		w->dlp = false;
		w->timeoutSec = HOTSPOT_AUTO_TIMEOUT_S;
		w->helperPath = helper;
		w->startMs = mpNowMs();
		w->nextFrameMs = w->startMs + 50.0;
		w->progressText = "Looking for another handheld...";
		MpWait* wp = w.get();
		auto wake = wakeHost;
		w->workerThread = std::thread([wp, wake]()
		{
			std::string out, err;
			const std::string timeoutArg = std::to_string(wp->timeoutSec);
			mpLogLine(std::string("mp-hotspot worker invoke: ") + wp->helperPath + " auto " + timeoutArg);
			auto onLine = [wp, wake](const std::string& line)
			{
				if (line.rfind("PROGRESS:", 0) == 0)
				{
					std::string msg = trimStr(line.substr(9));
					if (!msg.empty())
					{
						{
							std::lock_guard<std::mutex> l(wp->mu);
							wp->progressText = std::move(msg);
						}
						wp->progressDirty.store(true);
						if (wake) wake();
					}
				}
			};
			int rc = spawnAndCapture(wp->helperPath, "auto", timeoutArg.c_str(), &wp->childPid, out, err, onLine);
			if (rc != 0)
			{
				std::string summary = lastErrorLine(err);
				if (summary.empty()) summary = firstNonEmptyLine(out);
				mpLogLine("mp-hotspot worker failed: arg1=auto rc=" + std::to_string(rc) + (summary.empty() ? "" : " err=" + summary));
			}
			{
				std::lock_guard<std::mutex> l(wp->mu);
				wp->exitCode = rc;
				wp->stdoutStr = std::move(out);
				wp->stderrStr = std::move(err);
			}
			wp->jobDone.store(true);
			if (wake) wake();
		});
		mpWait = std::move(w);
	}

	bool Settings::mpUpdate(double t)
	{
		if (!mpWait) return false;

		if (mpWait->state == MpWait::CONNECTING)
		{
			if (mpWait->jobDone.load())
			{
				if (mpWait->workerThread.joinable()) mpWait->workerThread.join();
				int code = 1;
				std::string out, err;
				{
					std::lock_guard<std::mutex> l(mpWait->mu);
					code = mpWait->exitCode;
					out = mpWait->stdoutStr;
					err = mpWait->stderrStr;
				}
				const auto mode = mpWait->mode;
				const bool wasCancelling = mpWait->cancelling;
				if (code == 0 && !wasCancelling)
				{
					MpWait::Role role = MpWait::ROLE_NONE;
					if (mode == MpWait::MODE_USB)
					{
						const std::string first = firstNonEmptyLine(out);
						if (first == "host" || first.rfind("host ", 0) == 0) role = MpWait::ROLE_HOST;
						else if (first == "guest" || first.rfind("guest ", 0) == 0) role = MpWait::ROLE_GUEST;
					}
					else if (mode == MpWait::MODE_HOTSPOT_AUTO)
					{
						const std::string first = firstNonEmptyLine(out);
						if (first == "host" || first.rfind("host ", 0) == 0)
						{
							role = MpWait::ROLE_HOST;
						}
						else if (first == "join" || first.rfind("join ", 0) == 0)
						{
							role = MpWait::ROLE_GUEST;
							std::string parsedIp = "10.42.0.1";
							if (first.size() > 5)
							{
								std::string rest = trimStr(first.substr(5));
								size_t sp = rest.find_first_of(" \t");
								std::string tok = (sp == std::string::npos) ? rest : rest.substr(0, sp);
								if (validIpv4(tok)) parsedIp = tok;
							}
							mpWait->hostIp = parsedIp;
						}
					}
					else if (mode == MpWait::MODE_HOTSPOT_HOST)
						role = MpWait::ROLE_HOST;
					else
						role = MpWait::ROLE_GUEST;

					if (role != MpWait::ROLE_NONE)
					{
						mpWait->role = role;
						mpWait->state = MpWait::CONNECTED;
						mpWait->connectedMs = t;
						mpWait->bHoldStartMs = 0.0;
						mpWait->nextFrameMs = t + 50.0;
						return true;
					}
					mpWait.reset();
					if (mode == MpWait::MODE_HOTSPOT_AUTO)
					{
						stopHotspotIfActive(mpHotspotState, "unexpected-auto-output");
						mpRefresh();
						message = "Unexpected response from wireless multiplayer helper.";
					}
					else
					{
						mpRefresh();
						message = "Unexpected response from USB Cable helper.";
					}
					return true;
				}

				const bool wasCancel = wasCancelling || code == 130;
				if (code == 0 && wasCancelling)
				{
					mpLogLine(std::string("cancel-race: worker exited 0 while cancelling (mode=")
						+ (mode == MpWait::MODE_USB ? "usb" : mode == MpWait::MODE_HOTSPOT_AUTO ? "hotspot-auto" : mode == MpWait::MODE_HOTSPOT_HOST ? "hotspot-host" : "hotspot-join") + ")");
				}
				mpWait.reset();
				if (mode == MpWait::MODE_USB && code == 0 && wasCancelling)
				{
					std::string downOut;
					runHelper("mp-usb", "down", downOut);
				}
				else if (mode != MpWait::MODE_USB && access("/run/banana/mp-hotspot", F_OK) == 0)
				{
					stopHotspotIfActive(mpHotspotState, "cancel-cleanup");
				}
				mpRefresh();
				if (wasCancel)
					message = (mode == MpWait::MODE_USB) ? "USB Cable connection cancelled."
						: (mode == MpWait::MODE_HOTSPOT_AUTO) ? "Wireless multiplayer cancelled."
						: "Car Hotspot cancelled.";
				else if (mode == MpWait::MODE_USB && code == 4)
					message = "No USB cable detected (timed out). Check Green -> OTG and Blue -> DC/USB, then try again.";
				else
				{
					std::string line = lastErrorLine(err);
					if (line.rfind("mp-usb: ", 0) == 0) line = line.substr(8);
					else if (line.rfind("mp-hotspot: ", 0) == 0) line = line.substr(12);
					if (!line.empty())
						message = line;
					else if (mode == MpWait::MODE_USB)
						message = "USB Cable connection failed.";
					else if (mode == MpWait::MODE_HOTSPOT_AUTO)
						message = "Wireless multiplayer failed.";
					else if (mode == MpWait::MODE_HOTSPOT_HOST)
						message = "Failed to start Car Hotspot AP.";
					else
						message = "Could not join BananaDS-MP hotspot (start Host first).";
				}
				return true;
			}

			// Hold B for ~1 second to cancel (rapid B taps never cancel).
			if (!mpWait->cancelling && mpWait->bHoldStartMs > 0.0 && (t - mpWait->bHoldStartMs) >= MP_HOLD_CANCEL_MS)
			{
				mpWait->cancelling = true;
				MpWait::touchCancelFile(mpWait->mode);
				if (!mpWait->cancelThread.joinable())
				{
					std::string helper = mpWait->helperPath;
					mpWait->cancelThread = std::thread([helper]()
					{
						std::string out, err;
						spawnAndCapture(helper, "cancel", nullptr, nullptr, out, err);
					});
				}
				mpWait->nextFrameMs = t + 50.0;
				return true;
			}

			if (mpWait->progressDirty.exchange(false))
				return true;

			if (t >= mpWait->nextFrameMs)
			{
				mpWait->nextFrameMs = t + (mpWait->bHoldStartMs > 0.0 ? 33.0 : 66.0);
				return true;
			}
			return false;
		}

		// WAIT_CONNECTED: brief confirmation banner, then launch run-nds-mp in detected role.
		if ((t - mpWait->connectedMs) >= MP_LAUNCH_BANNER_MS)
		{
			const auto mode = mpWait->mode;
			const auto role = mpWait->role;
			const bool dlp = mpWait->dlp;
			const std::string hostIp = mpWait->hostIp;
			mpWait->launched = true;
			mpWait.reset();
			std::string wifiLocal;
			bool firmwareBoot = false;
			if (mode == MpWait::MODE_USB)
			{
				wifiLocal = (role == MpWait::ROLE_HOST) ? "host" : "join:10.42.1.1";
				firmwareBoot = (role == MpWait::ROLE_GUEST) && dlp;
			}
			else if (mode == MpWait::MODE_HOTSPOT_AUTO)
			{
				wifiLocal = (role == MpWait::ROLE_HOST) ? "host" : ("join:" + hostIp);
				firmwareBoot = false;
			}
			else if (mode == MpWait::MODE_HOTSPOT_HOST)
			{
				wifiLocal = "host";
				firmwareBoot = false;
			}
			else
			{
				wifiLocal = "join:10.42.0.1";
				firmwareBoot = dlp;
			}
			if (mpStartSession(wifiLocal, firmwareBoot, true) == LAUNCH)
			{
				mpPendingLaunch = true;
			}
			else
			{
				if (mode == MpWait::MODE_USB)
				{
					std::string downOut;
					runHelper("mp-usb", "down", downOut);
				}
				else
				{
					stopHotspotIfActive(mpHotspotState, "launch-failed");
				}
				mpRefresh();
			}
			return true;
		}
		if (t >= mpWait->nextFrameMs)
		{
			mpWait->nextFrameMs = t + 50.0;
			return true;
		}
		return false;
	}

	int Settings::mpWake(double t) const
	{
		if (!mpWait) return -1;
		return std::max(1, std::min(66, (int)(mpWait->nextFrameMs - t + 0.999)));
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

		const bool linkOn = stateActive(mpHotspotState) || stateActive(mpUsbState);
		const auto rows = visibleRows(mpTransport, linkOn, mpBiosMissing.empty());
		const int nRows = (int)rows.size();
		if (mpRow >= nRows) mpRow = std::max(0, nRows - 1);
		if (mpRow < mpTop) mpTop = mpRow;
		if (mpRow >= mpTop + MP_VIS) mpTop = mpRow - MP_VIS + 1;
		if (mpTop < 0) mpTop = 0;
	}

	void Settings::openMultiplayer()
	{
		mpCancelWait();
		mpPendingLaunch = false;
		mpRow = 0;
		mpTop = 0;
		mpBiosWarn = false;
		mpPendingDlp = false;
		message.clear();
		mpRefresh();
		// Auto-select transport: active link wins; otherwise default to kid-proof USB Cable on Track B.
		if (stateActive(mpHotspotState))
		{
			mpTransport = TR_HOTSPOT;
			mpTransportInit = true;
		}
		else if (stateActive(mpUsbState))
		{
			mpTransport = TR_USB;
			mpTransportInit = true;
		}
		else if (!mpTransportInit)
		{
			mpTransport = mpUsbFull ? TR_USB : TR_WIFI;
			mpTransportInit = true;
		}
		mpIp = localIpv4(mpTransport == TR_USB);
		// Land cursor directly on the single "USB Cable" button when in USB Cable transport.
		mpRow = (mpTransport == TR_USB) ? 1 : 0;
		mpTop = 0;
		page = MULTIPLAYER;
	}

	Settings::Result Settings::mpStartSession(const std::string& wifiLocal, bool firmwareBoot, bool skipNetCheck)
	{
		if (!skipNetCheck) mpRefresh();
		if (!skipNetCheck && mpIp.empty())
		{
			message = "Wi-Fi is not connected: connect in Settings > Network or switch Transport to Car Hotspot / USB Cable.";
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

	void Settings::releaseMultiplayer(Key k)
	{
		if (mpWait && k == Key::B && mpWait->bHoldStartMs > 0.0)
		{
			mpWait->bHoldStartMs = 0.0;
			mpWait->nextFrameMs = mpNowMs();
		}
	}

	Settings::Result Settings::pressMultiplayer(Key k)
	{
		// Strict button-mash lockout while async waiting modal is active:
		// swallow every input except tracking continuous Hold-B for ~1 second to cancel.
		if (mpWait)
		{
			if (k == Key::B && mpWait->state == MpWait::CONNECTING && !mpWait->cancelling && mpWait->bHoldStartMs <= 0.0)
			{
				mpWait->bHoldStartMs = mpNowMs();
				mpWait->nextFrameMs = mpWait->bHoldStartMs;
			}
			return NONE;
		}

		if (mpBiosWarn)
		{
			if (k == Key::A || k == Key::B || k == Key::START) { mpBiosWarn = false; return MOVED; }
			return NONE;
		}

		const bool linkOn = stateActive(mpHotspotState) || stateActive(mpUsbState);
		const auto rows = visibleRows(mpTransport, linkOn, mpBiosMissing.empty());
		const int nRows = (int)rows.size();
		if (mpRow >= nRows) mpRow = std::max(0, nRows - 1);
		const MpRow curRow = rows[mpRow];
		const int mcN = (int)mpRecentIps.size() + 1;
		const int dlpN = (int)mpRecentIps.size() + 2;

		auto clampScroll = [&](int total)
		{
			if (mpRow >= total) mpRow = std::max(0, total - 1);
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
				if (mpHotspotState.rfind("host ", 0) == 0)
				{
					mpLogLine("launchHost fast-path: already active (" + mpHotspotState + ")");
					return mpStartSession("host", false, true);
				}
				startMpHotspot(true, dlp);
				return MOVED;
			}
			return NONE;
		};

		auto launchJoin = [&](bool dlp) -> Settings::Result
		{
			if (dlp && !mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
			if (mpTransport == TR_HOTSPOT)
			{
				if (mpHotspotState.rfind("join ", 0) == 0 && mpHotspotState.rfind("join ?", 0) != 0)
				{
					mpLogLine("launchJoin fast-path: already active (" + mpHotspotState + ")");
					return mpStartSession("join:10.42.0.1", dlp, true);
				}
				startMpHotspot(false, dlp);
				return MOVED;
			}
			// Wi-Fi LAN: recent IP, Auto find (DLP), or keyboard IP entry.
			if (mpIp.empty())
			{
				message = "Wi-Fi is not connected: connect in Settings > Network or switch Transport to Car Hotspot / USB Cable.";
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
			clampScroll(nRows);
			return MOVED;
		case Key::LEFT: case Key::RIGHT:
		{
			const int d = k == Key::LEFT ? -1 : 1;
			message.clear();
			if (curRow == MP_TRANSPORT)
			{
				mpTransport = (mpTransport + d + TR_COUNT) % TR_COUNT;
				mpIp = localIpv4(mpTransport == TR_USB);
				clampScroll((int)visibleRows(mpTransport, linkOn, mpBiosMissing.empty()).size());
				return MOVED;
			}
			if (curRow == MP_PLAYERS) { mpPlayersIdx = (mpPlayersIdx + d + MP_PLAYER_NUM) % MP_PLAYER_NUM; return MOVED; }
			if (mpTransport == TR_WIFI && curRow == MP_JOIN_MC) { mpMcIpIdx = (mpMcIpIdx + d + mcN) % mcN; return MOVED; }
			if (mpTransport == TR_WIFI && curRow == MP_JOIN_DLP) { mpDlpIpIdx = (mpDlpIpIdx + d + dlpN) % dlpN; return MOVED; }
			return NONE;
		}
		case Key::Y:
		{
			if (mpTransport != TR_WIFI || (curRow != MP_JOIN_MC && curRow != MP_JOIN_DLP)) return NONE;
			mpRefresh();
			if (curRow == MP_JOIN_DLP && !mpBiosMissing.empty()) { mpBiosWarn = true; return MOVED; }
			if (mpIp.empty()) { message = "Wi-Fi is not connected: connect in Settings > Network first."; return MOVED; }
			mpPendingDlp = curRow == MP_JOIN_DLP;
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
			const bool linkNow = stateActive(mpHotspotState) || stateActive(mpUsbState);
			const auto rowsNow = visibleRows(mpTransport, linkNow, mpBiosMissing.empty());
			if (mpRow >= (int)rowsNow.size()) mpRow = std::max(0, (int)rowsNow.size() - 1);
			const MpRow rowNow = rowsNow[mpRow];

			if (rowNow == MP_TRANSPORT)
			{
				mpTransport = (mpTransport + 1) % TR_COUNT;
				mpIp = localIpv4(mpTransport == TR_USB);
				clampScroll((int)visibleRows(mpTransport, linkNow, mpBiosMissing.empty()).size());
				return MOVED;
			}
			if (rowNow == MP_USB_AUTO)
			{
				startMpUsbAuto(false);
				return MOVED;
			}
			if (rowNow == MP_USB_DLP)
			{
				startMpUsbAuto(true);
				return MOVED;
			}
			if (rowNow == MP_PLAYERS)
			{
				mpPlayersIdx = (mpPlayersIdx + 1) % MP_PLAYER_NUM;
				return MOVED;
			}
			if (rowNow == MP_HOST_MC) return launchHost(false);
			if (rowNow == MP_HOST_DLP) return launchHost(true);
			if (rowNow == MP_JOIN_MC) return launchJoin(false);
			if (rowNow == MP_JOIN_DLP) return launchJoin(true);
			if (rowNow == MP_STOP_LINK)
			{
				std::string out;
				stopHotspotIfActive(mpHotspotState, "stop-row");
				if (stateActive(mpUsbState)) runHelper("mp-usb", "down", out);
				mpRefresh();
				message = "Direct link stopped; normal Wi-Fi restored.";
				return MOVED;
			}
			return NONE;
		}
		case Key::B:
			message.clear();
			stopHotspotIfActive(mpHotspotState, "back");
			page = GAME;
			return MOVED;
		case Key::START:
			message.clear();
			stopHotspotIfActive(mpHotspotState, "close");
			close();
			return CLOSED;
		default: return NONE;
		}
	}

	Settings::Result Settings::touchMultiplayer(float cx, float cy)
	{
		(void)cx; (void)cy;
		// Strict lockout while waiting modal is active: swallow all touches.
		if (mpWait) return NONE;
		if (mpBiosWarn)
		{
			if (downY >= 418 && downY <= 466) return pressMultiplayer(Key::B);
			if (downY >= 170 && downY <= 310) return pressMultiplayer(Key::A);
			return NONE;
		}
		const bool linkOn = stateActive(mpHotspotState) || stateActive(mpUsbState);
		const auto rows = visibleRows(mpTransport, linkOn, mpBiosMissing.empty());
		const int nRows = (int)rows.size();
		if (mpRow >= nRows) mpRow = std::max(0, nRows - 1);
		const MpRow curRow = rows[mpRow];

		if (downY >= 418 && downY <= 466)
		{
			if (mpTransport == TR_WIFI && (curRow == MP_JOIN_MC || curRow == MP_JOIN_DLP) && downX >= 220 && downX <= 420)
				return pressMultiplayer(Key::Y);
			return pressMultiplayer(downX < 320 ? Key::B : Key::A);
		}
		for (int i = 0; i < MP_VIS && mpTop + i < nRows; i++)
		{
			const int idx = mpTop + i;
			const MpRow r = rows[idx];
			const float ry = 82 + i * 64;
			if (downY < ry || downY > ry + 56) continue;
			if (idx != mpRow) { mpRow = idx; message.clear(); return MOVED; }
			if (r == MP_TRANSPORT || r == MP_PLAYERS) return pressMultiplayer(downX < 320 ? Key::LEFT : Key::RIGHT);
			if (mpTransport == TR_WIFI && (r == MP_JOIN_MC || r == MP_JOIN_DLP) && downX >= 340 && downX <= 586)
				return pressMultiplayer(downX < 460 ? Key::LEFT : Key::RIGHT);
			return pressMultiplayer(Key::A);
		}
		return NONE;
	}

	void Settings::renderMpWaitModal()
	{
		SPal p = pal(light);
		const double t = mpNowMs();
		const double elapsed = std::max(0.0, t - mpWait->startMs);
		const Color greenCol = Color::hex(0x6ad07a);
		const Color blueCol = Color::hex(0x4ea3ff);
		const Color warnCol = Color::hex(0xff8a96);
		const Color amberCol = light ? Color::hex(0xb86b00) : Color::hex(0xffc95c);

		auto drawCenteredAt = [&](const std::string& s, bool medium, float size, float cx, float y, float maxW, const Color& c)
		{
			float sz = size;
			float w = text(s, medium, sz, 0, 0, c, false, 0, true);
			while (w > maxW && sz > 14.0f)
			{
				sz -= 1.5f;
				w = text(s, medium, sz, 0, 0, c, false, 0, true);
			}
			std::string shown = w > maxW ? fit(s, medium, sz, maxW) : s;
			w = text(shown, medium, sz, 0, 0, c, false, 0, true);
			text(shown, medium, sz, cx - w / 2.0f, y, c);
		};
		auto drawCentered = [&](const std::string& s, bool medium, float size, float y, float maxW, const Color& c)
		{
			drawCenteredAt(s, medium, size, 320.0f, y, maxW, c);
		};

		const bool isUsb = (mpWait->mode == MpWait::MODE_USB);
		const bool isHotspotAuto = (mpWait->mode == MpWait::MODE_HOTSPOT_AUTO);
		const bool isHotspotHost = (mpWait->mode == MpWait::MODE_HOTSPOT_HOST);
		std::string progress;
		if (!isUsb)
		{
			std::lock_guard<std::mutex> l(mpWait->mu);
			progress = mpWait->progressText;
		}

		// ---- Top screen (Screen 0): Full-screen waiting status + animated spinner ----
		beginScreen(0);
		box("screen", false, 0, 0, 640, 480);
		box("hero", false, 24, 24, 592, 432);

		{
			std::string tag;
			if (isUsb)
				tag = mpWait->dlp ? "USB DOWNLOAD PLAY" : "USB CABLE MULTIPLAYER";
			else if (isHotspotAuto)
				tag = "WIRELESS MULTIPLAYER";
			else if (isHotspotHost)
				tag = mpWait->dlp ? "CAR HOTSPOT \xe2\x80\x94 HOST (DLP)" : "CAR HOTSPOT \xe2\x80\x94 HOST";
			else
				tag = mpWait->dlp ? "CAR HOTSPOT \xe2\x80\x94 JOIN (DLP)" : "CAR HOTSPOT \xe2\x80\x94 JOIN";
			const float tw = text(tag, true, 16, 0, 0, p.muted, true, 1.4f, true);
			text(tag, true, 16, 320.0f - tw / 2.0f, 48, p.muted, true, 1.4f);
		}
		{
			AsNamed named(*this);
			drawCentered(pgTitle, true, 22, 74, 540, p.ink);
		}

		// Animated 8-dot circular spinner centered at (320, 174).
		const int head = ((int)(elapsed / 100.0)) % 8;
		const float cx = 320.0f, cy = 174.0f, rad = 32.0f;
		for (int i = 0; i < 8; i++)
		{
			const double ang = (double)i * (3.14159265358979323846 / 4.0) - 1.5707963267948966;
			const float dx = cx + (float)std::cos(ang) * rad;
			const float dy = cy + (float)std::sin(ang) * rad;
			Color dc = p.line;
			float sz = 8.0f;
			if (mpWait->state == MpWait::CONNECTED)
			{
				dc = greenCol;
				sz = 10.0f;
			}
			else if (mpWait->cancelling)
			{
				dc = ((i + head) % 2 == 0) ? warnCol : p.muted;
				sz = 9.0f;
			}
			else
			{
				const int dist = (head - i + 8) % 8;
				if (dist == 0) { dc = p.accent; sz = 12.0f; }
				else if (dist == 1) { dc = p.ink; sz = 10.0f; }
				else if (dist == 2) { dc = p.muted; sz = 9.0f; }
			}
			be->fill(X(dx - sz / 2.0f), X(dy - sz / 2.0f), X(sz), X(sz), dc);
		}

		if (mpWait->state == MpWait::CONNECTED)
		{
			std::string connText;
			if (isUsb)
			{
				connText = (mpWait->role == MpWait::ROLE_HOST)
					? "Connected as Player 1 (Host) \xe2\x80\x94 Launching..."
					: "Connected as Player 2 (Guest) \xe2\x80\x94 Launching...";
			}
			else if (isHotspotAuto)
			{
				connText = (mpWait->role == MpWait::ROLE_HOST)
					? "Wireless Room Ready (Host) \xe2\x80\x94 Launching..."
					: "Joined Wireless Room (Guest) \xe2\x80\x94 Launching...";
			}
			else if (isHotspotHost)
				connText = "Hotspot Ready (Host) \xe2\x80\x94 Launching...";
			else
				connText = "Connected to BananaDS-MP \xe2\x80\x94 Launching...";
			drawCentered(connText, true, 22, 240, 548, greenCol);
			drawCentered("Starting DS multiplayer...", false, 18, 294, 520, p.muted);
		}
		else if (mpWait->cancelling)
		{
			drawCentered("Cancelling...", true, 26, 240, 540, warnCol);
			drawCentered(isUsb ? "Resetting USB link..." : "Restoring Wi-Fi...", false, 18, 294, 520, p.muted);
		}
		else if (isUsb)
		{
			drawCentered("Waiting for USB Cable...", true, 26, 236, 540, p.ink);
			if (elapsed < USB_HINT_DELAY_MS)
			{
				box("slot", false, 72, 286, 496, 56);
				drawCentered("Green -> OTG  |  Blue -> DC/USB", true, 20, 302, 472, p.accent);
			}
			else
			{
				box("slot", false, 48, 282, 544, 72);
				wrapped("No cable detected yet \xe2\x80\x94 check Green -> OTG and Blue -> DC/USB", 18, 66, 294, 508, 3, amberCol);
			}

			const int sec = std::min(USB_AUTO_TIMEOUT_S, (int)(elapsed / 1000.0));
			char timerBuf[32];
			snprintf(timerBuf, sizeof(timerBuf), "%ds / %ds", sec, USB_AUTO_TIMEOUT_S);
			text("Hold B to Cancel", true, 18, 56, 398, p.muted);
			const float tw = text(timerBuf, true, 18, 0, 0, p.muted, false, 0, true);
			text(timerBuf, true, 18, 584.0f - tw, 398, p.muted);
		}
		else
		{
			const std::string heading = isHotspotAuto ? "Connecting Wirelessly..."
				: isHotspotHost ? "Starting Car Hotspot..."
				: "Joining Car Hotspot...";
			drawCentered(heading, true, 26, 236, 540, p.ink);

			if (progress.empty())
				progress = isHotspotAuto ? "Looking for another handheld..."
					: isHotspotHost ? "Starting 5 GHz Car Hotspot..."
					: "Searching for BananaDS-MP...";
			box("slot", false, 48, 282, 544, 68);
			const float progW = text(progress, true, 19, 0, 0, p.accent, false, 0, true);
			if (progW <= 508.0f)
				drawCentered(progress, true, 19, 304, 508, p.accent);
			else
				wrapped(progress, 18, 66, 294, 508, 2, p.accent);

			char timerBuf[32];
			if (isHotspotHost)
			{
				const int sec = (int)(elapsed / 1000.0);
				snprintf(timerBuf, sizeof(timerBuf), "%ds", sec);
			}
			else
			{
				const int sec = std::min(mpWait->timeoutSec, (int)(elapsed / 1000.0));
				snprintf(timerBuf, sizeof(timerBuf), "%ds / %ds", sec, mpWait->timeoutSec);
			}
			text("Hold B to Cancel", true, 18, 56, 398, p.muted);
			const float tw = text(timerBuf, true, 18, 0, 0, p.muted, false, 0, true);
			text(timerBuf, true, 18, 584.0f - tw, 398, p.muted);
		}
		be->endScreen();

		// ---- Bottom screen (Screen 1): Role guide + Hold-B progress bar (mash lockout) ----
		beginScreen(1);
		box("screen", false, 0, 0, 640, 480);
		box("hero", false, 24, 24, 592, 432);

		if (isUsb)
		{
			drawCentered("Connect the USB-C Cable", true, 24, 48, 540, p.ink);

			// Left card: Green -> OTG (Player 1 / Host)
			box("slot", false, 48, 102, 256, 150);
			be->fill(X(54), X(108), X(244), X(10), greenCol);
			{
				const float w1 = text("Green -> OTG", true, 21, 0, 0, greenCol, false, 0, true);
				text("Green -> OTG", true, 21, 176.0f - w1 / 2.0f, 134, greenCol);
				const float w2 = text("Player 1 (Host)", true, 18, 0, 0, p.ink, false, 0, true);
				text("Player 1 (Host)", true, 18, 176.0f - w2 / 2.0f, 174, p.ink);
				const float w3 = text("OTG port", false, 16, 0, 0, p.muted, false, 0, true);
				text("OTG port", false, 16, 176.0f - w3 / 2.0f, 208, p.muted);
			}

			// Right card: Blue -> DC/USB (Player 2 / Guest)
			box("slot", false, 336, 102, 256, 150);
			be->fill(X(342), X(108), X(244), X(10), blueCol);
			{
				const float w1 = text("Blue -> DC/USB", true, 21, 0, 0, blueCol, false, 0, true);
				text("Blue -> DC/USB", true, 21, 464.0f - w1 / 2.0f, 134, blueCol);
				const float w2 = text("Player 2 (Guest)", true, 18, 0, 0, p.ink, false, 0, true);
				text("Player 2 (Guest)", true, 18, 464.0f - w2 / 2.0f, 174, p.ink);
				const float w3 = text("DC/USB port", false, 16, 0, 0, p.muted, false, 0, true);
				text("DC/USB port", false, 16, 464.0f - w3 / 2.0f, 208, p.muted);
			}

			drawCentered("Never plug OTG into OTG.", false, 17, 274, 540, p.muted);
		}
		else if (isHotspotAuto)
		{
			drawCentered("Wireless Multiplayer", true, 24, 48, 540, p.ink);
			const bool hostOn = (mpWait->state == MpWait::CONNECTED && mpWait->role == MpWait::ROLE_HOST);
			const bool guestOn = (mpWait->state == MpWait::CONNECTED && mpWait->role == MpWait::ROLE_GUEST);

			// Left card: Player 1 (Host) — neutral while connecting, highlighted when connected as Host
			box("slot", false, 48, 102, 256, 150);
			if (hostOn)
			{
				be->fill(X(52), X(106), X(248), X(10), greenCol);
				be->fill(X(52), X(106), X(3), X(142), greenCol);
				be->fill(X(297), X(106), X(3), X(142), greenCol);
				be->fill(X(52), X(245), X(248), X(3), greenCol);
			}
			else
			{
				be->fill(X(54), X(108), X(244), X(6), greenCol);
			}
			drawCenteredAt("Player 1 (Host)", true, 20, 176.0f, 134, 236, hostOn ? greenCol : p.ink);
			drawCenteredAt("Starts the room", true, 18, 176.0f, 174, 236, hostOn ? p.ink : p.muted);
			drawCenteredAt("Automatic if first", false, 16, 176.0f, 208, 236, p.muted);

			// Right card: Player 2 (Guest) — neutral while connecting, highlighted when connected as Guest
			box("slot", false, 336, 102, 256, 150);
			if (guestOn)
			{
				be->fill(X(340), X(106), X(248), X(10), blueCol);
				be->fill(X(340), X(106), X(3), X(142), blueCol);
				be->fill(X(585), X(106), X(3), X(142), blueCol);
				be->fill(X(340), X(245), X(248), X(3), blueCol);
			}
			else
			{
				be->fill(X(342), X(108), X(244), X(6), blueCol);
			}
			drawCenteredAt("Player 2 (Guest)", true, 20, 464.0f, 134, 236, guestOn ? blueCol : p.ink);
			drawCenteredAt("Joins the room", true, 18, 464.0f, 174, 236, guestOn ? p.ink : p.muted);
			drawCenteredAt("Automatic if found", false, 16, 464.0f, 208, 236, p.muted);

			drawCentered("Press Wireless on both handhelds \xe2\x80\x94 no router needed.", false, 17, 274, 540, p.muted);
		}
		else
		{
			drawCentered("Car Hotspot Multiplayer", true, 24, 48, 540, p.ink);

			// Left card: Player 1 (Host) — highlighted when MODE_HOTSPOT_HOST
			box("slot", false, 48, 102, 256, 150);
			if (isHotspotHost)
			{
				be->fill(X(52), X(106), X(248), X(10), greenCol);
				be->fill(X(52), X(106), X(3), X(142), greenCol);
				be->fill(X(297), X(106), X(3), X(142), greenCol);
				be->fill(X(52), X(245), X(248), X(3), greenCol);
			}
			else
			{
				be->fill(X(54), X(108), X(244), X(6), greenCol);
			}
			drawCenteredAt("Player 1 (Host)", true, 20, 176.0f, 134, 236, isHotspotHost ? greenCol : p.muted);
			drawCenteredAt("AP: BananaDS-MP", true, 18, 176.0f, 174, 236, isHotspotHost ? p.ink : p.muted);
			drawCenteredAt("5 GHz (2.4 GHz auto)", false, 16, 176.0f, 208, 236, p.muted);

			// Right card: Player 2 (Guest) — highlighted when MODE_HOTSPOT_JOIN
			box("slot", false, 336, 102, 256, 150);
			if (!isHotspotHost)
			{
				be->fill(X(340), X(106), X(248), X(10), blueCol);
				be->fill(X(340), X(106), X(3), X(142), blueCol);
				be->fill(X(585), X(106), X(3), X(142), blueCol);
				be->fill(X(340), X(245), X(248), X(3), blueCol);
			}
			else
			{
				be->fill(X(342), X(108), X(244), X(6), blueCol);
			}
			drawCenteredAt("Player 2 (Guest)", true, 20, 464.0f, 134, 236, !isHotspotHost ? blueCol : p.muted);
			drawCenteredAt("Joins BananaDS-MP", true, 18, 464.0f, 174, 236, !isHotspotHost ? p.ink : p.muted);
			drawCenteredAt("Auto-connects to Host", false, 16, 464.0f, 208, 236, p.muted);

			drawCentered(isHotspotHost
				? "Guest selects Car Hotspot -> Join once AP is ready."
				: "Make sure Player 1 started Car Hotspot Host first.",
				false, 17, 274, 540, p.muted);
		}

		if (mpWait->state == MpWait::CONNECTED)
		{
			std::string roleMsg;
			if (isUsb)
			{
				roleMsg = (mpWait->role == MpWait::ROLE_HOST)
					? "Player 1 (Host) ready \xe2\x80\x94 launching!"
					: "Player 2 (Guest) ready \xe2\x80\x94 launching!";
			}
			else if (isHotspotAuto)
			{
				roleMsg = (mpWait->role == MpWait::ROLE_HOST)
					? "Player 1 (Host) ready \xe2\x80\x94 launching!"
					: "Player 2 (Guest) ready \xe2\x80\x94 launching!";
			}
			else if (isHotspotHost)
				roleMsg = "Hotspot AP ready \xe2\x80\x94 launching!";
			else
				roleMsg = "Joined BananaDS-MP \xe2\x80\x94 launching!";
			drawCentered(roleMsg, true, 20, 356, 520, greenCol);
			meter(120, 396, 400, 1.0);
		}
		else if (mpWait->cancelling)
		{
			drawCentered("Cancelling...", true, 20, 356, 520, warnCol);
			meter(120, 396, 400, 1.0);
		}
		else
		{
			const double holdFrac = mpWait->bHoldStartMs > 0.0
				? std::min(1.0, std::max(0.0, (t - mpWait->bHoldStartMs) / MP_HOLD_CANCEL_MS))
				: 0.0;
			const std::string holdLabel = holdFrac > 0.0 ? "Keep holding B to Cancel..." : "Hold B to Cancel";
			drawCentered(holdLabel, true, 20, 356, 520, holdFrac > 0.0 ? warnCol : p.ink);
			meter(120, 396, 400, holdFrac);
		}
		be->endScreen();
	}

	void Settings::renderMultiplayer()
	{
		if (mpWait)
		{
			renderMpWaitModal();
			return;
		}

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
		const auto rows = visibleRows(mpTransport, linkOn, mpBiosMissing.empty());
		const int nRows = (int)rows.size();
		if (mpRow >= nRows) mpRow = std::max(0, nRows - 1);
		const MpRow curRow = rows[mpRow];

		auto rowLabel = [&](MpRow r) -> const char*
		{
			switch (r)
			{
			case MP_TRANSPORT: return "Transport";
			case MP_USB_AUTO: return "USB Cable";
			case MP_USB_DLP: return "USB Download Play";
			case MP_HOST_MC: return "Host Multi-Card";
			case MP_HOST_DLP: return "Host Download Play";
			case MP_JOIN_MC: return "Join Multi-Card";
			case MP_JOIN_DLP: return "Join Download Play";
			case MP_PLAYERS: return "Max players";
			case MP_STOP_LINK: return stateActive(mpHotspotState) ? "Stop Hotspot / Restore Wi-Fi" : "Stop USB Cable Link";
			default: return "";
			}
		};

		auto rowValue = [&](MpRow r) -> std::string
		{
			switch (r)
			{
			case MP_TRANSPORT: return transportName(mpTransport);
			case MP_USB_AUTO:
				return mpUsbFull ? "Play (Auto)" : "Track B kernel";
			case MP_USB_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				return mpUsbFull ? "Play (Auto)" : "Track B kernel";
			case MP_HOST_MC:
				if (mpTransport == TR_HOTSPOT)
					return mpHotspotState.rfind("host ", 0) == 0 ? "AP 10.42.0.1" : (mpHotspotAvail ? "Start AP" : "Needs hostapd");
				return mpIp.empty() ? "No Wi-Fi" : mpIp;
			case MP_HOST_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				if (mpTransport == TR_HOTSPOT)
					return mpHotspotState.rfind("host ", 0) == 0 ? "AP 10.42.0.1" : (mpHotspotAvail ? "Start AP" : "Needs hostapd");
				return mpIp.empty() ? "No Wi-Fi" : mpIp;
			case MP_JOIN_MC:
				if (mpTransport == TR_HOTSPOT) return "Auto (BananaDS-MP)";
				return mpMcIpIdx < (int)mpRecentIps.size() ? mpRecentIps[mpMcIpIdx] : "Enter IP...";
			case MP_JOIN_DLP:
				if (!mpBiosMissing.empty()) return "BIOS missing";
				if (mpTransport == TR_HOTSPOT) return "Auto (BananaDS-MP)";
				if (mpDlpIpIdx == 0) return "Auto find";
				return mpDlpIpIdx <= (int)mpRecentIps.size() ? mpRecentIps[mpDlpIpIdx - 1] : "Enter IP...";
			case MP_PLAYERS:
				return std::to_string(MP_PLAYER_COUNTS[mpPlayersIdx]) + " players";
			case MP_STOP_LINK:
				return stateActive(mpHotspotState) ? "Active" : "Connected";
			default: return "";
			}
		};

		auto rowHelp = [&](MpRow r) -> std::string
		{
			if (!message.empty()) return message;
			switch (r)
			{
			case MP_TRANSPORT:
				if (mpTransport == TR_WIFI)
					return "Wi-Fi LAN: both handhelds connect to the same router or phone hotspot. Fast-forward is locked and menu pause syncs automatically.";
				if (mpTransport == TR_HOTSPOT)
					return "Car Hotspot (routerless): Host creates a 5 GHz WPA2 hotspot (2.4 GHz auto-fallback, BananaDS-MP on 10.42.0.1) via hostapd + udhcpd; Guest auto-connects with zero IP typing.";
				return "USB Cable: plug Green into OTG (Player 1) and Blue into DC/USB (Player 2), then press A on USB Cable on both handhelds. Roles are detected automatically.";
			case MP_USB_AUTO:
				return "One-button USB Cable play! Plug Green -> OTG and Blue -> DC/USB, then press A on both handhelds. Player 1 (Host) and Player 2 (Guest) are chosen automatically.";
			case MP_USB_DLP:
				if (!mpBiosMissing.empty())
					return "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details.";
				return "Single-card DS Download Play over USB Cable. Green (OTG) automatically hosts the game while Blue (DC/USB) automatically boots the DS menu.";
			case MP_HOST_MC:
				if (mpTransport == TR_HOTSPOT)
					return "Starts AP 'BananaDS-MP' (10.42.0.1) and hosts this game. Guests choose Car Hotspot > Join Multi-Card.";
				return mpIp.empty()
					? "Connect both handhelds to the same Wi-Fi network in Settings > Network, or switch Transport to Car Hotspot / USB Cable."
					: "Hosts this game on " + mpIp + " (UDP 7063-7065). Share this IP with peers, then open Wireless Multi-Card inside the game.";
			case MP_HOST_DLP:
				if (!mpBiosMissing.empty())
					return "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details.";
				if (mpTransport == TR_HOTSPOT)
					return "Starts AP 'BananaDS-MP' (10.42.0.1) and hosts DS Download Play. Guests choose Car Hotspot > Join Download Play.";
				return "Hosts DS Download Play on " + mpIp + ". Open Single-Card / Download Play inside the game while guests choose Join Download Play.";
			case MP_JOIN_MC:
				if (mpTransport == TR_HOTSPOT)
					return "Joins the host's 'BananaDS-MP' hotspot automatically via DHCP and connects to 10.42.0.1 (start Host first).";
				return "Joins a Multi-Card host on Wi-Fi LAN. Use Left/Right for recent IPs, Y to type a new IP, or A to launch.";
			case MP_JOIN_DLP:
				if (!mpBiosMissing.empty())
					return "Missing in " + biosDir() + ": " + mpBiosMissing + ". Press A for details.";
				if (mpTransport == TR_HOTSPOT)
					return "Connects to 'BananaDS-MP' and boots the real DS menu (@firmware) joined to 10.42.0.1, then tap DS Download Play.";
				return "Boots the real DS menu (@firmware, empty cart slot) to receive Download Play. Pick Auto find, a recent IP, or Enter IP....";
			case MP_PLAYERS:
				return "Maximum consoles allowed in a hosted LAN session (2, 3, 4, or 8). Applies to Host Multi-Card and Host Download Play.";
			case MP_STOP_LINK:
				return "Stops the active Car Hotspot or USB Cable link and restores your normal BananaOS Wi-Fi connection.";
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
			if (mpUsbState.rfind("host ", 0) == 0) statusLine = "USB Cable active: Player 1 (Host) 10.42.1.1";
			else if (mpUsbState.rfind("guest ", 0) == 0) statusLine = "USB Cable active: Player 2 (Guest) 10.42.1.2";
			else { statusLine = mpUsbFull ? "USB Cable ready (Green -> OTG | Blue -> DC/USB)" : "USB Cable needs Track B kernel"; statusCol = mpUsbFull ? p.accent : warnCol; }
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
		helpText(rowHelp(curRow), helpTop, HELP_BOTTOM, !message.empty() ? warnCol : p.muted);
		be->endScreen();

		beginScreen(1);
		box("screen", false, 0, 0, 640, 480);
		box("bubble", false, 18, 14, 604, 54);
		text("Advanced Multiplayer", true, 22, 38, 28, p.ink);
		for (int i = 0; i < MP_VIS && mpTop + i < nRows; i++)
		{
			const int idx = mpTop + i;
			const MpRow r = rows[idx];
			const bool on = idx == mpRow;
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
		if (mpTransport == TR_WIFI && (curRow == MP_JOIN_MC || (curRow == MP_JOIN_DLP && mpBiosMissing.empty())))
		{
			const float yw = faceWidth("Y", "Type IP");
			face("Y", "Type IP", 320 - yw / 2.0f, yw);
		}
		const char* act = (curRow == MP_TRANSPORT || curRow == MP_PLAYERS) ? "Change"
			: curRow == MP_STOP_LINK ? "Stop"
			: (curRow == MP_USB_AUTO) ? "Connect"
			: (curRow == MP_USB_DLP) ? (!mpBiosMissing.empty() ? "Details" : "Connect")
			: (curRow == MP_HOST_DLP || curRow == MP_JOIN_DLP) && !mpBiosMissing.empty() ? "Details"
			: mpTransport == TR_WIFI && ((curRow == MP_JOIN_MC && mpMcIpIdx >= (int)mpRecentIps.size())
				|| (curRow == MP_JOIN_DLP && mpDlpIpIdx > (int)mpRecentIps.size())) ? "Type IP"
			: (curRow == MP_HOST_MC || curRow == MP_HOST_DLP) ? "Host" : "Join";
		const float aw = faceWidth("A", act);
		face("A", act, 622 - aw, aw);
		be->endScreen();
	}
}
