// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include "phone.h"
#include "mobile/session.h"
#include "mobile/data.h"
#include "mobile/messages.h"
#include "audio/audio.h"
#include "wlan/wlan.h"

static bool read_value(const char *path, char *s, size_t cap)
{
	FILE *f = fopen(path, "r");
	bool ok = f && fgets(s, cap, f);

	if (f)
		fclose(f);
	if (!ok)
		snprintf(s, cap, "-");
	s[strcspn(s, "\r\n")] = 0;
	return ok;
}

static void show(const char *name, const char *path)
{
	char buf[256];

	read_value(path, buf, sizeof(buf));
	printf("%-14s %s\n", name, buf);
}

int status(void)
{
	struct utsname uts;
	char udc[96], path[192];
	glob_t names = {0};
	size_t i;

	if (!uname(&uts))
		printf("BL8000 Alpine " BL8000_RELEASE "   %s %s\n", uts.release, uts.machine);
	show("Alpine", "/etc/alpine-release");
	show("uptime", "/proc/uptime");
	display_info();
	show("CPUs", "/sys/devices/system/cpu/online");
	show("WDK", "/sys/kernel/mt6877_wdk/status");
	show("TOPRGU", "/sys/kernel/mt6877_wdk/toprgu");
	show("WDT timeout", "/sys/class/watchdog/watchdog0/timeout");
	show("WDT state", "/sys/class/watchdog/watchdog0/state");
	show("USB profile", RUN "usb");
	if (read_value(GADGET "UDC", udc, sizeof(udc)) && *udc) {
		printf("%-14s %s\n", "UDC", udc);
		snprintf(path, sizeof(path), "/sys/class/udc/%s/state", udc);
		show("USB state", path);
		snprintf(path, sizeof(path), "/sys/class/udc/%s/current_speed", udc);
		show("USB speed", path);
	}
	show("Ethernet", RUN "net");
	show("sshd PID", RUN "sshd.pid");
	show("first net ms", RUN "net_ms");
	show("first ACM ms", RUN "acm_ms");
	show("host key ms", RUN "key_ms");
	show("SSH start ms", RUN "ssh_ms");
	show("SSH PID ms", RUN "pid_ms");
	if (!glob("/sys/class/input/event*/device/name", 0, NULL, &names))
		for (i = 0; i < names.gl_pathc; i++)
			show("input", names.gl_pathv[i]);
	globfree(&names);
	return 0;
}

/* Observe two periods of the 31 s timer without taking ownership of it. */
static int watch_timers(void)
{
	unsigned long long last, prev = 0;
	unsigned changes = 0, reloads = 0, left, prior = 0, enabled;
	unsigned plug, check, kick, hung, suspend, i;
	char cpu[192], hw[80];
	bool all_enabled = true, unhealthy = false;

	for (i = 0; i <= 35; i++) {
		if (!read_value("/sys/kernel/mt6877_wdk/status", cpu, sizeof(cpu)) ||
		    !read_value("/sys/kernel/mt6877_wdk/toprgu", hw, sizeof(hw)) ||
		    sscanf(cpu, "online=%x required=%x seen=%x last_ns=%llu hung=%u suspend=%u",
			   &plug, &check, &kick, &last, &hung, &suspend) != 6 ||
		    sscanf(hw, "enabled=%u left_s=%u", &enabled, &left) != 2) {
			fprintf(stderr, "MT6877 watchdog status unavailable\n");
			return 1;
		}
		printf("%02us  %s  %s\n", i * 2, hw, cpu);
		fflush(stdout);
		all_enabled &= enabled == 1;
		unhealthy |= hung || suspend || !check || !plug;
		if (i && last > prev)
			changes++;
		if (i && left > prior)
			reloads++;
		prev = last;
		prior = left;
		if (i < 35)
			sleep(2);
	}
	printf("WDK progress samples=%u  TOPRGU counter increases=%u\n",
	       changes, reloads);
	return !all_enabled || unhealthy || changes < 2 || reloads < 2;
}

int regulators(void)
{
	glob_t regs = {0};
	size_t i;

	if (glob("/sys/class/regulator/regulator.*", 0, NULL, &regs)) {
		fprintf(stderr, "No regulator class entries\n");
		globfree(&regs);
		return 1;
	}
	puts("name                 state       microvolts  hw_status   users");
	for (i = 0; i < regs.gl_pathc; i++) {
		char path[256], name[80], state[64], uv[32], hw[64], users[32];

		snprintf(path, sizeof(path), "%s/name", regs.gl_pathv[i]);
		read_value(path, name, sizeof(name));
		snprintf(path, sizeof(path), "%s/state", regs.gl_pathv[i]);
		read_value(path, state, sizeof(state));
		snprintf(path, sizeof(path), "%s/microvolts", regs.gl_pathv[i]);
		read_value(path, uv, sizeof(uv));
		snprintf(path, sizeof(path), "%s/status", regs.gl_pathv[i]);
		read_value(path, hw, sizeof(hw));
		snprintf(path, sizeof(path), "%s/num_users", regs.gl_pathv[i]);
		read_value(path, users, sizeof(users));
		printf("%-20s %-11s %-11s %-11s %s\n", name, state, uv, hw, users);
	}
	globfree(&regs);
	return 0;
}

static int fingerprint(const char *path)
{
	pid_t child = fork(), got;
	int status;

	if (child < 0)
		return 1;
	if (!child) {
		execl("/usr/bin/ssh-keygen", "ssh-keygen", "-l", "-E", "sha256",
		      "-f", path, (char *)NULL);
		_exit(127);
	}
	do {
		got = waitpid(child, &status, 0);
	} while (got < 0 && errno == EINTR);
	return got != child || !WIFEXITED(status) || WEXITSTATUS(status);
}

int authorize(void)
{
	char line[1024], tmp[] = RUN "enroll.XXXXXX";
	char *end;
	int fd, bad;

	if (geteuid() || access(RUN "net", R_OK)) {
		fprintf(stderr, "Use root on local ACM with USB Ethernet up\n");
		return 1;
	}
	if (isatty(STDIN_FILENO)) {
		printf("Paste ONE OpenSSH ed25519 PUBLIC key for lab: ");
		fflush(stdout);
	}
	if (!fgets(line, sizeof(line), stdin) || !strchr(line, '\n') ||
	    strncmp(line, "ssh-ed25519 ", 12))
		goto invalid;
	end = line + 12 + strcspn(line + 12, " \t\r\n");
	if (end - (line + 12) != 68)
		goto invalid;
	*end++ = '\n';
	*end = 0;
	fd = mkstemp(tmp);
	if (fd < 0)
		return 1;
	bad = write(fd, line, end - line) != end - line || fchmod(fd, 0644);
	if (close(fd) || bad || fingerprint(tmp) || rename(tmp, AUTH)) {
		unlink(tmp);
		goto invalid;
	}
	puts("One lab key installed in RAM. Run phone hostkey before connecting.");
	return 0;
invalid:
	fprintf(stderr, "Invalid public key or write error. No keys changed.\n");
	return 1;
}

int hostkey(void)
{
	if (access(HOST_PUB, R_OK)) {
		fprintf(stderr, "Host key pending. Check phone status and phone authorize.\n");
		return 1;
	}
	return fingerprint(HOST_PUB);
}

int main(int argc, char **argv)
{
	const char *cmd = argc == 2 ? argv[1] : "";

	if (argc && !strcmp(argv[0], WL_HOOK))
		return wlan_lease(argc, argv);
	if (!strcmp(cmd, "release")) {
		puts(BL8000_RELEASE);
		return 0;
	}
	if (!strcmp(cmd, "sim")) {
		char line[4097];

		if (getuid() || geteuid())
			return 2;
		if (!read_value("/sys/kernel/bl8000_sim/state", line, sizeof(line))) {
			fputs("SIM tray attributes unavailable\n", stderr);
			return 1;
		}
		puts(line);
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "sleep"))
		return sleep_command(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "audio"))
		return audio_command(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "wifi"))
		return wifi_command(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "gpu"))
		return gpu_command(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "modem"))
		return modem_command(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "data"))
		return data_command(argc, argv);
	if (argc > 1 && !strcmp(argv[1], "sms"))
		return sms_command(argc, argv);
	if (argc > 1 && (!strcmp(argv[1], "radio") || !strcmp(argv[1], "call") ||
			 !strcmp(argv[1], "voice") || !strcmp(argv[1], "ims") || !strcmp(argv[1], "ussd")))
		return radio_command(argc, argv);
	if (argc > 1 && (!strcmp(argv[1], "port") || !strcmp(argv[1], "charge") ||
			 !strcmp(argv[1], "gauge") || !strcmp(argv[1], "trial")))
		return trial_cmd(argc, argv);
	if (argc > 1 && (!strcmp(argv[1], "usb-meter") ||
			 !strcmp(argv[1], "touch") || !strcmp(argv[1], "battery") ||
			 !strcmp(argv[1], "charger") || !strcmp(argv[1], "sensors")))
		return peripheral_cmd(argc, argv);
	if (!strcmp(cmd, "storage"))
		return devices_cmd(cmd);
	if (!strcmp(cmd, "heat"))
		return heat_cmd();
	if (argc > 1 && !strcmp(argv[1], "panel-sleep"))
		return argc > 3 ? 2 : panel_sleep_cmd(argc == 3 ? argv[2] : NULL);
	if (argc > 1 && !strcmp(argv[1], "refresh"))
		return argc > 3 ? 2 : refresh_cmd(argc == 3 ? argv[2] : NULL);
	if (argc > 1 && (!strcmp(argv[1], "idle") || !strcmp(argv[1], "history")))
		return history_cmd(argc, argv);
	if (argc > 1 && (!strcmp(argv[1], "display") || !strcmp(argv[1], "screen") ||
			 !strcmp(argv[1], "kms") ||
			 !strcmp(argv[1], "pattern") || !strcmp(argv[1], "brightness")))
		return display_cmd(argc, argv);
	if (!strcmp(cmd, "init"))
		return supervise();
	if (!strcmp(cmd, "keys"))
		return keys(true);
	if (!strcmp(cmd, "status"))
		return status();
	if (!strcmp(cmd, "power"))
		return regulators();
	if (!strcmp(cmd, "watchdog"))
		return watch_timers();
	if (!strcmp(cmd, "authorize"))
		return authorize();
	if (!strcmp(cmd, "hostkey"))
		return hostkey();
	if (!strcmp(cmd, "poweroff") || !strcmp(cmd, "reboot") || !strcmp(cmd, "fastboot"))
		return request_action(cmd);
	puts("phone status | keys | power | watchdog | authorize | hostkey");
	puts("phone display | brightness [0..255] | pattern [bars|black|white|red|green|blue]");
	puts("phone panel-sleep [arm|disarm] (manual DCS sleep, retain rails)");
	puts("phone refresh [measure|60|90|120|restore] (main display, console only)");
	puts("phone screen [on|off|toggle] | kms [path|irq|probe|bars|flip|mali]");
	puts("phone storage | battery | charger");
	puts("phone port | charge [assess] | gauge [sample] (cached unless explicitly requested)");
	puts("phone trial [watch|frame|meter|stop] (one capture after unplugging the PC)");
	puts("phone trial [charge|otg|source|pd|pps] (" BL8000_RELEASE "-lab only, explicit one-shot test)");
	puts("phone sleep [auto|off|once] (battery only, screen off, Power or USB wake)");
	puts("phone audio [status|record SECONDS [0|6|12|18]|receiver [louder]|speaker|discard] (1..30 s)");
	puts("phone sim (board wiring and shared tray; card status requires the modem)");
	puts("phone modem [status|power-status|check-dma|check-nvdata|check-ccif|start-nvdata|start-ccif-nvdata|ping|stop]");
	puts("phone modem check-eea | start-eea-nvdata (EEA V09 slot A only, manual trust)");
	puts("phone modem {start|start-ccif} /run/<private-root>");
	puts("phone radio start {auto|1|2} | status [SLOT] | report | probe [SLOT] | stop");
	puts("phone radio access SLOT (read registration, NR option and packet bearer)");
	puts("phone radio on 1|2|both | off | auto SLOT | modes SLOT | mode SLOT ANDROID_ID");
	puts("phone radio scan SLOT (foreground local terminal, up to 15 min)");
	puts("phone radio manual SLOT [gsm|umts|lte|nr] (operator code from stdin)");
	puts("phone sms storage SLOT (SIM capacity, no message read)");
	puts("phone ussd status|start SLOT | read|reply|cancel SLOT ID (private terminal)");
	puts("phone ims status|probe|watch SLOT | on|off SLOT (EEA packet session, explicit confirmation)");
	puts("phone radio pin SLOT (one local hidden PIN entry only if requested by SIM)");
	puts("phone call list|dial|answer|reject SLOT | hangup SLOT INDEX (number from stdin)");
	puts("phone call watch SLOT | admit|decline SLOT TICKET (early indication, no answer)");
	puts("phone call hold|resume|second|private|tone SLOT INDEX");
	puts("phone call swap|merge|transfer SLOT ACTIVE HELD");
	puts("phone call take|dismiss|replace SLOT ACTIVE WAITING");
	puts("phone voice prepare | status | start|group|ims SLOT INDEX | mute mic|ear|both|off | stop");
	puts("phone wifi [status|memory|caps|join|roles|check-nvdata|start-nvdata|stop] (memory, caps, join and roles read cached state)");
	puts("phone wifi connect wpa2|wpa3|wpa2-group-tkip [internet] (SSID and passphrase on stdin only)");
	puts("phone wifi ap start [internet] (WPA2-PSK CCMP, hidden input on local TTY)");
	puts("phone wifi direct find|go|client|join (local TTY, select peer for one PBC pairing)");
	puts("phone wifi link|disconnect");
	puts("phone gpu [status|limits|budget|start|stop|min|auto|info|frame]");
	puts("phone-check gpu-frame (one visible Mali check with power cleanup)");
	puts("phone data status | allow SLOT | up SLOT [auto|v4|v6|dual] | down SLOT | disallow SLOT");
	puts("phone sms status|on|off|list SLOT | send SLOT [report] | read|forget SLOT ID");
	puts("phone touch [identify|start|test|stop]");
	puts("SPI touch starts at probe. stop/start pause/resume input without resetting the panel.");
	puts("phone sensors [identify|accel|gyro|mag|light|proximity|pressure|stop]");
	puts("phone sensors sample accel|gyro|mag|light|proximity (one active reading)");
	puts("phone usb-meter (manual MT6360 input and die readings)");
	puts("phone-collect [--meter|--sensors] (one RAM report for the lab)");
	puts("phone-check [snapshot|gpu|gpu-frame|wifi-cal|wifi|wifi-profile|wifi-wpa2|wifi-wpa3|wifi-wpa2-group-tkip|dma|nvdata|md-power|ccif|meter|pack] (one diagnostic, RAM archive)");
	puts("phone heat | history | idle [auto|observe|compare]");
	puts("phone poweroff | reboot | fastboot");
	return argc == 1 || !strcmp(cmd, "help") ? 0 : 2;
}
