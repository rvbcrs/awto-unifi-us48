// SPDX-License-Identifier: GPL-2.0
/*
 * loopd: loop protection for the open UniFi switch firmware (UniFi "keepalive", switch.port.N.keepalive; stock FASTPATH
 * calls it loop protection and error-disables the port).
 *
 * Every second one frame leaves each watched front port: ethertype 0x9000 (IEEE 802.3 loopback), to the multicast address
 * 09:00:09:09:13:a6 that every switch floods, carrying a number drawn at start (this switch, this boot) and the port it
 * left. When one of our frames comes back in on a front port, there is a loop outside: the port it came in on is taken
 * down and marked error-disabled (<dir>/<port>), or the port it left when only that one is watched. A frame from a port
 * that is already error-disabled is ignored (that port broke the loop). RSTP sees loops through switches that pass BPDUs
 * first: a port it blocks drops our frame at ingress. loopd catches what it cannot see (a loop behind a switch that eats
 * BPDUs, a cable looped back on one port). The ASIC floods no unknown multicast between bridge ports or to the CPU:
 * us48_cmic traps this address to the CPU (L2_USER_ENTRY, us48_cmic_sw.c l2u_trap), so the frame arrives on the port
 * it came in on, also when STP blocks that port; loopd therefore skips ports the bridge does not forward on.
 *
 * inform-status reports the mark as error_disabled; inform-cmd port-recovery, or the port set up again by the
 * controller (cfg-apply), removes it and brings the port up.
 *
 *   loopd [-f ports-file] [-d errdisable-dir]   ports-file: port numbers (cfg-apply), re-read when it changes
 *   loopd -T                                    selftest (frame build and parse)
 *
 * Port N is the netdev geN or xeN. ponytail: the 1 s interval and the immediate shutdown are fixed (stock: transmit
 * interval 5 s, action shutdown); a knob when someone needs another.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define MAXPORT		64
#define ETYPE		0x9000			/* IEEE 802.3 loopback (ECTP) */
#define FRAME_LEN	60			/* minimum Ethernet frame without FCS */
static const uint8_t DST[6] = { 0x09, 0x00, 0x09, 0x09, 0x13, 0xa6 };
static const char MAGIC[8] = "UFWLOOP1";

static const char *ports_path = "/tmp/keepalive", *dis_dir = "/run/errdisable";
static uint32_t nonce;
static int watched[MAXPORT + 1];

/* frame: DST, source MAC, type, MAGIC, nonce (BE), port (BE), padding */
static void build(uint8_t *f, const uint8_t *src, uint32_t n, int port)
{
	memset(f, 0, FRAME_LEN);
	memcpy(f, DST, 6);
	memcpy(f + 6, src, 6);
	f[12] = ETYPE >> 8, f[13] = ETYPE & 0xff;
	memcpy(f + 14, MAGIC, 8);
	f[22] = n >> 24, f[23] = n >> 16, f[24] = n >> 8, f[25] = n;
	f[26] = port >> 8, f[27] = port;
}

/* the port one of our frames left, or 0 (not ours, short, foreign); an 802.1Q tag in the data is skipped */
static int parse(const uint8_t *f, size_t len, uint32_t n)
{
	size_t o = 12;
	int port;

	if (len >= 18 && f[12] == 0x81 && f[13] == 0x00)
		o = 16;
	if (len < o + 16 || f[o] != ETYPE >> 8 || f[o + 1] != (ETYPE & 0xff) || memcmp(f + o + 2, MAGIC, 8))
		return 0;
	if ((uint32_t)(f[o + 10] << 24 | f[o + 11] << 16 | f[o + 12] << 8 | f[o + 13]) != n)
		return 0;
	port = f[o + 14] << 8 | f[o + 15];
	return port >= 1 && port <= MAXPORT ? port : 0;
}

/* "geN" / "xeN" -> N, else 0 */
static int port_of(const char *ifn)
{
	char *e;
	long n;

	if ((ifn[0] != 'g' && ifn[0] != 'x') || ifn[1] != 'e' || ifn[2] < '1' || ifn[2] > '9')
		return 0;
	n = strtol(ifn + 2, &e, 10);
	return *e || n > MAXPORT ? 0 : (int)n;
}

static unsigned port_ifindex(int port)
{
	char n[IFNAMSIZ];
	unsigned i;

	snprintf(n, sizeof n, "ge%d", port);
	if ((i = if_nametoindex(n)))
		return i;
	snprintf(n, sizeof n, "xe%d", port);
	return if_nametoindex(n);
}

/* blank-separated port numbers -> w[]; anything else is skipped */
static void parse_ports(const char *s, int *w)
{
	char *e;
	long n;

	memset(w, 0, sizeof(int) * (MAXPORT + 1));
	while (*s) {
		n = strtol(s, &e, 10);
		if (e == s) {
			s++;
			continue;
		}
		if (n >= 1 && n <= MAXPORT)
			w[n] = 1;
		s = e;
	}
}

static void load_ports(void)
{
	static struct timespec seen;
	struct stat st;
	char buf[512] = "";
	FILE *f;

	if (stat(ports_path, &st)) {
		if (seen.tv_sec || seen.tv_nsec)
			memset(watched, 0, sizeof watched);
		seen.tv_sec = seen.tv_nsec = 0;
		return;
	}
	if (st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec)
		return;
	seen = st.st_mtim;
	if ((f = fopen(ports_path, "r"))) {
		size_t n = fread(buf, 1, sizeof buf - 1, f);

		buf[n] = 0;
		fclose(f);
	}
	parse_ports(buf, watched);
	syslog(LOG_INFO, "watching ports: %s", buf[0] && buf[0] != '\n' ? buf : "none\n");
}

static int disabled(int port)
{
	char p[256];

	snprintf(p, sizeof p, "%s/%d", dis_dir, port);
	return access(p, F_OK) == 0;
}

/*
 * false while the bridge's STP does not forward on the port (RSTP discarding, 802.1D listening/learning/blocking): STP
 * holds that loop. The switch traps our frame to the CPU on a blocked port too, so loopd checks this itself.
 */
static int stp_forwarding(const char *ifn)
{
	char p[64], st[4] = "";
	FILE *f;

	snprintf(p, sizeof p, "/sys/class/net/%s/brport/state", ifn);
	if (!(f = fopen(p, "r")))
		return 1;	/* not a bridge port */
	if (!fgets(st, sizeof st, f))
		st[0] = 0;
	fclose(f);
	return st[0] == '3';	/* BR_STATE_FORWARDING */
}

/* mark first (inform-status), then down */
static void err_disable(int sk, int port, int from, int in)
{
	char p[256], n[IFNAMSIZ];
	struct ifreq r = { 0 };
	FILE *f;

	mkdir(dis_dir, 0755);
	snprintf(p, sizeof p, "%s/%d", dis_dir, port);
	if ((f = fopen(p, "w"))) {
		fprintf(f, "loop: frame sent on port %d came in on port %d\n", from, in);
		fclose(f);
	}
	syslog(LOG_WARNING, "loop: frame sent on port %d came in on port %d, port %d error-disabled", from, in, port);
	if (!if_indextoname(port_ifindex(port), n))
		return;
	snprintf(r.ifr_name, sizeof r.ifr_name, "%s", n);
	if (ioctl(sk, SIOCGIFFLAGS, &r) == 0) {
		r.ifr_flags &= ~IFF_UP;
		if (ioctl(sk, SIOCSIFFLAGS, &r))
			syslog(LOG_ERR, "port %d: cannot take %s down: %m", port, n);
	}
}

static void send_all(int sk)
{
	uint8_t f[FRAME_LEN];
	int p;

	for (p = 1; p <= MAXPORT; p++) {
		struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(ETYPE), .sll_halen = 6 };
		struct ifreq r = { 0 };

		if (!watched[p] || disabled(p) || !(a.sll_ifindex = port_ifindex(p)) || !if_indextoname(a.sll_ifindex, r.ifr_name) ||
		    !stp_forwarding(r.ifr_name))
			continue;
		if (ioctl(sk, SIOCGIFFLAGS, &r) || !(r.ifr_flags & IFF_RUNNING) || ioctl(sk, SIOCGIFHWADDR, &r))
			continue;	/* no link: nothing to send to */
		memcpy(a.sll_addr, DST, 6);
		build(f, (const uint8_t *)r.ifr_hwaddr.sa_data, nonce, p);
		sendto(sk, f, sizeof f, 0, (struct sockaddr *)&a, sizeof a);	/* ponytail: a lost frame is sent again in 1 s */
	}
}

static void receive(int sk)
{
	uint8_t f[256];
	struct sockaddr_ll a;
	socklen_t al = sizeof a;
	char n[IFNAMSIZ];
	ssize_t len = recvfrom(sk, f, sizeof f, MSG_DONTWAIT, (struct sockaddr *)&a, &al);
	int from, in, t;

	if (len <= 0 || a.sll_pkttype == PACKET_OUTGOING || !(from = parse(f, len, nonce)))
		return;
	if (!if_indextoname(a.sll_ifindex, n) || !(in = port_of(n)) || !stp_forwarding(n))
		return;		/* br0 and other non-ports see the same frame; STP blocks this port */
	t = watched[in] ? in : watched[from] ? from : 0;
	if (!t || disabled(t) || (from != in && disabled(from)))
		return;
	err_disable(sk, t, from, in);
}

static int selftest(void)
{
	uint8_t f[FRAME_LEN + 4], mac[6] = { 2, 0, 0, 0, 0, 5 }, tag[FRAME_LEN + 4];
	int w[MAXPORT + 1];

	build(f, mac, 0x12345678, 7);
	if (parse(f, FRAME_LEN, 0x12345678) != 7 || parse(f, FRAME_LEN, 0x12345679) || parse(f, 27, 0x12345678))
		return puts("loopd selftest: frame"), 1;
	memcpy(tag, f, 12);
	tag[12] = 0x81, tag[13] = 0, tag[14] = 0, tag[15] = 10;
	memcpy(tag + 16, f + 12, FRAME_LEN - 12);
	if (parse(tag, FRAME_LEN + 4, 0x12345678) != 7)
		return puts("loopd selftest: tagged frame"), 1;
	f[14] = 'X';
	if (parse(f, FRAME_LEN, 0x12345678))
		return puts("loopd selftest: magic"), 1;
	build(f, mac, 1, 65);
	if (parse(f, FRAME_LEN, 1))
		return puts("loopd selftest: port range"), 1;
	if (port_of("ge12") != 12 || port_of("xe25") != 25 || port_of("br0") || port_of("ge0") || port_of("ge1x") || port_of("ge99"))
		return puts("loopd selftest: port names"), 1;
	parse_ports("3 5\n64 65 x;9 0", w);
	if (!w[3] || !w[5] || !w[64] || !w[9] || w[0] || w[4])
		return puts("loopd selftest: ports file"), 1;
	return puts("loopd selftest: ok"), 0;
}

int main(int argc, char **argv)
{
	/* accept ethertype 0x9000, also behind one 802.1Q tag left in the data */
	struct sock_filter code[] = {
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETYPE, 3, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETH_P_8021Q, 0, 3),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 16),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETYPE, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, 256),
		BPF_STMT(BPF_RET | BPF_K, 0),
	};
	struct sock_fprog prog = { .len = sizeof code / sizeof code[0], .filter = code };
	struct timespec now, next;
	int c, sk;

	while ((c = getopt(argc, argv, "Tf:d:")) != -1) {
		if (c == 'T')
			return selftest();
		else if (c == 'f')
			ports_path = optarg;
		else if (c == 'd')
			dis_dir = optarg;
		else
			return fprintf(stderr, "usage: loopd [-f ports-file] [-d errdisable-dir] | -T\n"), 2;
	}
	openlog("loopd", LOG_PID, LOG_DAEMON);
	if (getrandom(&nonce, sizeof nonce, 0) != sizeof nonce)
		nonce = time(NULL) ^ getpid();
	sk = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (sk < 0 || setsockopt(sk, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof prog)) {
		syslog(LOG_ERR, "packet socket: %m");
		return 1;
	}
	clock_gettime(CLOCK_MONOTONIC, &next);
	for (;;) {
		struct pollfd pfd = { .fd = sk, .events = POLLIN };
		long ms;

		clock_gettime(CLOCK_MONOTONIC, &now);
		ms = (next.tv_sec - now.tv_sec) * 1000 + (next.tv_nsec - now.tv_nsec) / 1000000;
		if (ms <= 0) {
			load_ports();
			send_all(sk);
			next = now;	/* late (busy CPU): no burst to catch up */
			next.tv_sec++;
			continue;
		}
		if (poll(&pfd, 1, ms) > 0)
			receive(sk);
	}
}
