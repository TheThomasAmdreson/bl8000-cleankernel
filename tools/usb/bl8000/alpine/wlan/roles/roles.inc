/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by station.c. Use the existing owner and its credential-checked
 * private controller for every role. The only interactive round trip after
 * fork is a bounded menu and an integer on the inherited launcher pair.
 */
#define WL_MENU_MAGIC UINT32_C(0x424c504d)
#define WL_PEERS 16
#define WL_SELECTION_MS 30000

struct role_menu {
	uint32_t magic;
	unsigned int count;
	struct {
		char label[33];
		char suffix[9];
	} row[WL_PEERS];
};

static const char *role_name(enum wl_role role)
{
	switch (role) {
	case WL_STATION: return "station";
	case WL_AP: return "ap";
	case WL_DIRECT_FIND: return "direct-find";
	case WL_DIRECT_GO: return "direct-go";
	case WL_DIRECT_CLIENT: return "direct-client";
	case WL_DIRECT_JOIN: return "direct-join";
	default: return "unknown";
	}
}

static void role_show(const struct wl_role_report *r)
{
	if (r->kind == WL_STATION)
		return;
	printf("wlan_role=%s peers=%u negotiated=%u group=%u authorized=%u "
	       "dhcp_server=%u leases=%u\n", role_name(r->kind), r->peers,
	       (unsigned int)r->negotiated, (unsigned int)r->group,
	       (unsigned int)r->authorized, (unsigned int)r->server, r->leases);
}

static int role_terminal(void)
{
	struct stat input, output;
	struct termios tty;

	if (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO) ||
	    fstat(STDIN_FILENO, &input) || fstat(STDERR_FILENO, &output) ||
	    input.st_rdev != output.st_rdev || tcgetattr(STDIN_FILENO, &tty) ||
	    !(tty.c_lflag & ICANON))
		return -ENOTTY;
	return 0;
}

static int role_prompt(int fd, enum wl_role role)
{
	struct pollfd fds[] = {
		{ .fd = fd, .events = POLLIN },
		{ .fd = STDIN_FILENO, .events = POLLIN },
	};
	struct role_menu menu = {};
	char line[8] = {};
	unsigned int i, id = 0;
	uint32_t magic;
	ssize_t n;
	int ret;

	fputs("Wi-Fi Direct discovery (10 s)...\n", stderr);
	ret = wait_in(fd, 45000);
	if (ret)
		return ret;
	if (recv(fd, &magic, sizeof(magic), MSG_PEEK) != (ssize_t)sizeof(magic))
		return -EPIPE;
	if (magic == WL_MAGIC)
		return 0; /* The normal final report contains a setup error. */
	if (magic != WL_MENU_MAGIC || recv(fd, &menu, sizeof(menu), MSG_TRUNC) !=
	    (ssize_t)sizeof(menu) || menu.count > WL_PEERS || role_terminal()) {
		ret = -EPROTO;
		goto out;
	}
	for (i = 0; i < menu.count; i++)
		fprintf(stderr, "%2u  %-32.32s  ...%.8s\n", i + 1, menu.row[i].label,
			menu.row[i].suffix);
	if (!menu.count)
		fputs("No Wi-Fi Direct peers found.\n", stderr);
	if (!menu.count || role == WL_DIRECT_FIND)
		goto out;
	/* Discard typeahead. An empty or invalid response always cancels.
	 * STOP, sleep and owner failure also interrupt the foreground prompt.
	 */
	if (tcflush(STDIN_FILENO, TCIFLUSH)) {
		ret = -errno;
		goto out;
	}
	fputs("Check peer. Choose its number for one PBC pairing, Enter cancels > ", stderr);
	ret = poll(fds, 2, WL_SELECTION_MS);
	if (ret < 0) {
		ret = -errno;
		goto out;
	}
	ret = 0;
	if (fds[0].revents)
		goto out;
	if (fds[1].revents == POLLIN) {
		n = read(STDIN_FILENO, line, sizeof(line));
		if ((n == 2 || n == 3) && line[n - 1] == '\n' &&
		    strspn(line, "0123456789") == (size_t)n - 1) {
			id = (unsigned int)(line[0] - '0');
			if (n == 3)
				id = id * 10 + (unsigned int)(line[1] - '0');
		}
		if (id > menu.count || n == (ssize_t)sizeof(line))
			id = 0;
	}
	if (tcflush(STDIN_FILENO, TCIFLUSH))
		id = 0;
	if (send(fd, &id, sizeof(id), MSG_NOSIGNAL) != (ssize_t)sizeof(id))
		ret = -EPIPE;
	else if (id)
		fputs("Confirm the same pairing on the selected device now.\n", stderr);
out:
	wl_wipe(line, sizeof(line));
	wl_wipe(&menu, sizeof(menu));
	return ret;
}

static int role_wait(struct owner *o, int ms, unsigned int *choice)
{
	int64_t start = clock_ms();

	while (!cancelled && !o->quit) {
		struct pollfd fds[] = {
			{ .fd = o->listener, .events = POLLIN },
			{ .fd = o->launcher, .events = POLLIN },
			{ .fd = o->monitor, .events = POLLIN },
		};
		int64_t now = clock_ms();
		int ret;

		if (start < 0 || now < start)
			return -EIO;
		if (now - start >= ms)
			return choice ? -ETIMEDOUT : 0;
		if (child_state(&o->supplicant) != 1 || o->monitor < 0)
			return -EPIPE;
		if (o->direct.error)
			return o->direct.error;
		ret = check_board(o, false);
		if (ret)
			return ret;
		ret = poll(fds, 3, 150);
		if (ret < 0)
			return -errno;
		if ((fds[0].revents | fds[1].revents | fds[2].revents) &
		    (POLLHUP | POLLERR | POLLNVAL))
			return -EPIPE;
		if (fds[0].revents && serve_one(o))
			return -EIO;
		if (fds[2].revents)
			monitor_read(o);
		if (fds[1].revents) {
			if (!choice || recv(o->launcher, choice, sizeof(*choice), MSG_TRUNC) !=
			    (ssize_t)sizeof(*choice))
				return -EPROTO;
			return admission(o);
		}
	}
	return -ECANCELED;
}

/* Peer strings are untrusted. Only a validated device address can become a
 * command argument. Name and address suffix are for the local TTY alone.
 */
static int role_peers(struct owner *o, struct role_menu *menu, char address[][18])
{
	char cmd[48] = "P2P_PEER FIRST", reply[8192];
	unsigned int i;
	int ret = 0;

	while (menu->count < WL_PEERS) {
		unsigned int row = menu->count;
		const char *name;

		ret = admission(o);
		if (!ret)
			ret = exchange(o, cmd, reply, sizeof(reply));
		if (ret || !strcmp(reply, "FAIL\n"))
			break;
		if (!role_address(reply) || reply[17] != '\n') {
			ret = -EPROTO;
			break;
		}
		for (i = 0; i < row; i++)
			if (!memcmp(address[i], reply, 17))
				goto out;
		memcpy(address[row], reply, 17);
		address[row][17] = 0;
		memcpy(menu->row[row].suffix, reply + 9, 8);
		name = strstr(reply, "\ndevice_name=");
		if (name) {
			name += sizeof("\ndevice_name=") - 1;
			for (i = 0; i < 32 && name[i] && name[i] != '\n'; i++) {
				unsigned char c = (unsigned char)name[i];

				menu->row[row].label[i] =
					((c < 127 && isalnum(c)) || strchr(" .-_", c)) ?
					(char)c : '?';
			}
		}
		menu->count++;
		snprintf(cmd, sizeof(cmd), "P2P_PEER NEXT-%.17s", address[row]);
		monitor_read(o);
	}
out:
	wl_wipe(reply, sizeof(reply));
	wl_wipe(cmd, sizeof(cmd));
	return ret;
}

static int role_find(struct owner *o)
{
	static const char *const settings[] = {
		"SET p2p_no_group_iface 1", "SET persistent_reconnect 0",
		"SET device_name BL8000", "SET device_type 10-0050F204-5",
		"SET config_methods virtual_push_button", "SET p2p_passphrase_len 32",
		"SET max_num_sta 1", "SET p2p_group_idle 30",
	};
	struct role_menu menu = { .magic = WL_MENU_MAGIC };
	struct wl_role_report *r = &o->report.role;
	char address[WL_PEERS][18] = {};
	unsigned int choice = 0;
	size_t i;
	int ret;

	for (i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
		ret = admission(o);
		if (!ret)
			ret = expect(o, settings[i], "OK\n");
		if (ret)
			return ret;
	}
	/* Intent 0 alone allows a tie. Exclude every local GO channel for a
	 * client before negotiation. Still validate the negotiated role.
	 */
	if (r->kind == WL_DIRECT_CLIENT || r->kind == WL_DIRECT_JOIN) {
		ret = expect(o, "SET p2p_no_go_freq 1-100000", "OK\n");
		if (ret)
			return ret;
	}
	monitor_open(o);
	if (o->monitor < 0)
		return -EPIPE;
	ret = admission(o);
	if (!ret)
		ret = expect(o, "P2P_FIND 60", "OK\n");
	if (!ret)
		ret = role_wait(o, 10000, NULL);
	if (!ret)
		ret = role_peers(o, &menu, address);
	r->peers = menu.count;
	if (!ret && send(o->launcher, &menu, sizeof(menu), MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(menu))
		ret = -EPIPE;
	if (!ret && r->kind != WL_DIRECT_FIND) {
		ret = menu.count ? role_wait(o, WL_SELECTION_MS + 1000, &choice) : -ENOENT;
		if (!ret && (!choice || choice > menu.count))
			ret = -ECANCELED;
		if (!ret)
			memcpy(o->direct.peer, address[choice - 1], sizeof(o->direct.peer));
	}
	wl_wipe(address, sizeof(address));
	wl_wipe(&menu, sizeof(menu));
	if (!ret)
		ret = expect(o, "P2P_STOP_FIND", "OK\n");
	return ret;
}

static int role_pair(struct owner *o)
{
	enum wl_role role = o->report.role.kind;
	char cmd[96];
	int n, ret = role_find(o);

	if (ret || role == WL_DIRECT_FIND)
		return ret;
	if (!role_address(o->direct.peer) || o->monitor < 0 || o->direct.error)
		return -EPROTO;
	if (role == WL_DIRECT_GO)
		ret = wlan_lan_prepare(&o->lan, &o->link, false);
	if (!ret)
		ret = admission(o);
	if (ret)
		return ret;
	o->report.progress.step = WL_STEP_SELECT;
	n = snprintf(cmd, sizeof(cmd), "P2P_CONNECT %.17s pbc %s", o->direct.peer,
		     role == WL_DIRECT_GO ? "go_intent=15 freq=2437" :
		     role == WL_DIRECT_CLIENT ? "go_intent=0" : "join");
	ret = n < 1 || (size_t)n >= sizeof(cmd) ? -EOVERFLOW : expect(o, cmd, "OK\n");
	wl_wipe(cmd, sizeof(cmd));
	o->report.progress.selected = !ret;
	return ret;
}

/* Applied to the still disabled, fresh profile 0. The caller supplies the
 * same RSN/PSK-only profile and CCMP pair/group as the strict station mode.
 */
static int role_ap_profile(struct owner *o)
{
	static const char *const settings[] = {
		"SET p2p_disabled 1", "SET ap_isolate 1",
		"SET_NETWORK 0 mode 2", "SET_NETWORK 0 frequency 2437",
		"SET_NETWORK 0 wps_disabled 1",
	};
	char reply[8192];
	size_t i;
	int ret;

	if (o->report.mode != WL_MODE_WPA2 || o->report.role.kind != WL_AP)
		return -EINVAL;
	/* The runtime SET p2p_disabled setting alone does not disable a
	 * previously initialized global P2P context in supplicant 2.11.
	 */
	ret = exchange(o, "STATUS", reply, sizeof(reply));
	if (!ret && strstr(reply, "p2p_device_address="))
		ret = expect(o, "P2P_SET disabled 1", "OK\n");
	wl_wipe(reply, sizeof(reply));
	if (ret)
		return ret;
	for (i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
		ret = admission(o);
		if (!ret)
			ret = expect(o, settings[i], "OK\n");
		if (ret)
			return ret;
	}
	return 0;
}

static int role_checked(struct owner *o, char *reply, size_t size)
{
	struct wl_role_report *r = &o->report.role;
	int ret;

	if (role_direct(r->kind)) {
		monitor_read(o);
		if (o->monitor < 0 || o->direct.error)
			return o->direct.error ? o->direct.error : -EPIPE;
	}
	ret = role_status(r, &o->report.progress, reply);
	if (ret != 1)
		return ret;
	ret = exchange(o, "STATUS-DRIVER", reply, size);
	if (ret)
		return ret;
	if (!role_driver(reply, r->kind, o->link.ifindex))
		return -EPROTO;
	if (r->kind == WL_DIRECT_GO) {
		char cmd[24];

		/* A cached AP-STA-CONNECTED event cannot keep a departed peer
		 * authorized. Recheck the selected interface before IP and on
		 * subsequent link checks, even if a disconnect event was lost.
		 */
		if (!role_address(o->direct.iface))
			return -EPROTO;
		snprintf(cmd, sizeof(cmd), "STA %.17s", o->direct.iface);
		ret = exchange(o, cmd, reply, size);
		wl_wipe(cmd, sizeof(cmd));
		if (ret)
			return ret;
		if (!role_authorized(&o->direct, reply))
			return -ENOLINK;
	} else if (role_direct(r->kind) && !role_bssid(&o->direct, reply)) {
		return -ENOLINK;
	}
	return 1;
}

static int role_serve(struct owner *o)
{
	int ret;

	o->report.progress.step = WL_STEP_APPLY;
	o->leasing = clock_ms();
	ret = wlan_lan_start(&o->lan);
	if (ret)
		return ret;
	o->report.associated = o->report.role.kind == WL_DIRECT_GO;
	o->online = clock_ms();
	o->report.phase = WL_ONLINE;
	o->report.progress.step = WL_STEP_ONLINE;
	return 0;
}

static void role_release(struct owner *o)
{
	if (o->control >= 0 && o->supplicant > 1 && o->report.progress.selected) {
		if (o->report.role.kind == WL_AP)
			expect(o, "DISABLE_NETWORK 0", "OK\n");
		else if (role_direct(o->report.role.kind))
			expect(o, o->report.role.group ? "P2P_GROUP_REMOVE wlan0" :
			       "P2P_CANCEL", "OK\n");
	}
	/* These are best effort requests. The definitive shutdown is reaping
	 * the private supplicant, followed by LAN and interface cleanup.
	 */
	wl_wipe(&o->direct, sizeof(o->direct));
}
