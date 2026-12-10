// sonix_btattach: loads the firmware into the Broadcom Bluetooth chip on a UART
// and hands the line to the kernel as hci0 -- what brcm_patchram_plus does, the
// same commands in the same order, without its four seconds of waiting.
//
// Where those seconds go, measured on a V3 Blaze (BCM4343A1, 46 KB of .hcd):
// the whole download takes 240 ms at 3 Mbaud. Its last record launches the new
// firmware, the chip restarts into it, and the HCI reset patchram sends next
// arrives while it is still restarting and is lost. patchram has no retry but
// an alarm(4): four seconds later it sends the reset again, which is answered
// at once. The chip is in fact ready 124 ms after the launch, every time. So
// here the reset is sent again every 20 ms until it is answered, and hci0 is
// there in about 0.4 s instead of 4.3.
//
// Everything else is patchram's own sequence and its own bytes, read out of
// the firmware's binary: reset, baud rate, minidriver, the records, reset,
// baud rate, address, low-power mode, line discipline. It takes the options
// the player has always passed patchram, so either can be started the same
// way, and like patchram it then stays, holding the line: hci0 lives exactly
// as long as this process does, and SIGTERM is how it is taken down.
//
// Every answer is matched to the command it answers by opcode, which patchram
// does not do: a reset sent twice is answered twice, and the second answer
// must not be read as the answer to the baud rate change that follows it.
//
// Exits 1, saying why on stderr (the player's log), whenever the chip does not
// answer, so the player can fall back to brcm_patchram_plus without waiting.

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

// Kernel UAPI, spelled out: the toolchain has no Bluetooth headers.
#define N_HCI 15
#define HCIUARTSETPROTO _IOW('U', 200, int)
#define HCI_UART_H4 0

#define RESET_RETRY_MS 20		  // how often a reset nobody answered is sent again
#define RESET_AT_POWER_ON_MS 2000 // for the first one, after the radio switch
#define RESET_AFTER_LAUNCH_MS 3000
#define COMMAND_MS 1000			  // any other command

static int uart = -1;
static struct termios tio;

static long now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void fail(const char *what) {
	fprintf(stderr, "sonix_btattach: %s\n", what);
	exit(1);
}

static void set_speed(speed_t speed) {
	cfsetospeed(&tio, speed);
	cfsetispeed(&tio, speed);
	tcsetattr(uart, TCSANOW, &tio);
}

static bool read_full(unsigned char *buf, size_t n, long deadline) {
	size_t got = 0;
	while (got < n) {
		long left = deadline - now_ms();
		if (left <= 0) {
			return false;
		}
		struct pollfd p = {.fd = uart, .events = POLLIN};
		int ready = poll(&p, 1, (int)left);
		if (ready < 0 && errno == EINTR) {
			continue;
		}
		if (ready <= 0) {
			return false;
		}
		ssize_t r = read(uart, buf + got, n - got);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r <= 0) {
			return false;
		}
		got += (size_t)r;
	}
	return true;
}

static bool send_all(const unsigned char *cmd, size_t len) {
	while (len > 0) {
		ssize_t w = write(uart, cmd, len);
		if (w < 0 && errno == EINTR) {
			continue;
		}
		if (w <= 0) {
			return false;
		}
		cmd += w;
		len -= (size_t)w;
	}
	return true;
}

// The status of the Command Complete for this opcode, or -1 at the deadline.
// Anything else the chip says meanwhile is read and dropped.
static int wait_complete(uint16_t opcode, long deadline) {
	for (;;) {
		unsigned char type;
		if (!read_full(&type, 1, deadline)) {
			return -1;
		}
		if (type != 0x04) {
			continue; // not an event: noise from a chip that is starting up
		}
		unsigned char head[2], params[255];
		if (!read_full(head, 2, deadline) || !read_full(params, head[1], deadline)) {
			return -1;
		}
		if (head[0] == 0x0e && head[1] >= 3 && (params[1] | params[2] << 8) == opcode) {
			return head[1] >= 4 ? params[3] : 0; // Command Complete
		}
		if (head[0] == 0x0f && head[1] >= 4 && (params[2] | params[3] << 8) == opcode && params[0] != 0) {
			return params[0]; // Command Status, refused
		}
	}
}

// Sends one H4 command packet and waits for its answer. True on status 0.
static bool command(const unsigned char *cmd, size_t len, int timeout_ms) {
	uint16_t opcode = (uint16_t)(cmd[1] | cmd[2] << 8);
	return send_all(cmd, len) && wait_complete(opcode, now_ms() + timeout_ms) == 0;
}

static const unsigned char HCI_RESET[] = {0x01, 0x03, 0x0c, 0x00};
static const unsigned char DOWNLOAD_MINIDRIVER[] = {0x01, 0x2e, 0xfc, 0x00};
// Sleep mode 1 (UART), as patchram's --enable_lpm sends it.
static const unsigned char WRITE_SLEEP_MODE[] = {0x01, 0x27, 0xfc, 0x0c, 0x01, 0x01, 0x01, 0x01,
												 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00};

// A reset, sent again every RESET_RETRY_MS until it is answered -- but only
// once the last one has actually left: with hardware flow control a chip that
// is not listening yet holds the line, and a queue of resets would all arrive
// together when it lets go.
static bool reset_until_answered(int budget_ms) {
	long give_up = now_ms() + budget_ms;
	while (now_ms() < give_up) {
		int queued = 0;
		if (ioctl(uart, TIOCOUTQ, &queued) != 0 || queued == 0) {
			if (!send_all(HCI_RESET, sizeof(HCI_RESET))) {
				return false;
			}
		}
		if (wait_complete(0x0c03, now_ms() + RESET_RETRY_MS) == 0) {
			return true;
		}
	}
	return false;
}

static void change_baud_rate(unsigned rate, speed_t speed) {
	unsigned char cmd[] = {0x01, 0x18, 0xfc, 0x06, 0x00, 0x00, (unsigned char)rate, (unsigned char)(rate >> 8),
						   (unsigned char)(rate >> 16), (unsigned char)(rate >> 24)};
	if (!command(cmd, sizeof(cmd), COMMAND_MS)) {
		fail("the chip did not take the baud rate");
	}
	set_speed(speed);
}

static speed_t speed_of(unsigned rate) {
	switch (rate) {
	case 115200: return B115200;
	case 230400: return B230400;
	case 460800: return B460800;
	case 921600: return B921600;
	case 1000000: return B1000000;
	case 1500000: return B1500000;
	case 2000000: return B2000000;
	case 3000000: return B3000000;
	case 4000000: return B4000000;
	default: return 0;
	}
}

// The .hcd file is HCI commands without their packet type: a two-byte opcode,
// a length and the parameters, one after another, ending with Launch RAM.
static int download(int hcd) {
	int records = 0;
	unsigned char cmd[260];
	for (;;) {
		ssize_t got = read(hcd, &cmd[1], 3);
		if (got == 0) {
			return records;
		}
		if (got != 3 || read(hcd, &cmd[4], cmd[3]) != cmd[3]) {
			fail("the firmware file is cut short");
		}
		cmd[0] = 0x01;
		if (!command(cmd, (size_t)cmd[3] + 4, COMMAND_MS)) {
			fprintf(stderr, "sonix_btattach: record %d (opcode 0x%02x%02x) not answered\n", records + 1, cmd[2],
					cmd[1]);
			exit(1);
		}
		records++;
	}
}

static void usage(void) {
	fail("usage: sonix_btattach --patchram FILE --bd_addr AA:BB:CC:DD:EE:FF [--baudrate N] "
		 "[--use_baudrate_for_download] [--tosleep=US] [--enable_lpm] [--enable_hci] [--no2bytes] TTY");
}

int main(int argc, char **argv) {
	const char *firmware = NULL, *tty = NULL, *address = NULL;
	unsigned rate = 0;
	long tosleep_us = 0;
	bool for_download = false, lpm = false, hci = false;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "--patchram") == 0 && i + 1 < argc) {
			firmware = argv[++i];
		} else if (strcmp(a, "--bd_addr") == 0 && i + 1 < argc) {
			address = argv[++i];
		} else if (strcmp(a, "--baudrate") == 0 && i + 1 < argc) {
			rate = (unsigned)strtoul(argv[++i], NULL, 10);
		} else if (strncmp(a, "--tosleep=", 10) == 0) {
			tosleep_us = strtol(a + 10, NULL, 10);
		} else if (strcmp(a, "--use_baudrate_for_download") == 0) {
			for_download = true;
		} else if (strcmp(a, "--enable_lpm") == 0) {
			lpm = true;
		} else if (strcmp(a, "--enable_hci") == 0) {
			hci = true;
		} else if (strcmp(a, "--no2bytes") == 0) {
			// the minidriver's answer is a plain Command Complete here
		} else if (a[0] != '-' && !tty) {
			tty = a;
		} else {
			usage();
		}
	}
	unsigned addr[6];
	if (!firmware || !tty || !address ||
		sscanf(address, "%2x:%2x:%2x:%2x:%2x:%2x", &addr[0], &addr[1], &addr[2], &addr[3], &addr[4], &addr[5]) != 6) {
		usage();
	}
	speed_t fast = rate ? speed_of(rate) : 0;
	if (rate && !fast) {
		fail("that baud rate has no termios speed");
	}

	long began = now_ms();
	int hcd = open(firmware, O_RDONLY | O_CLOEXEC);
	if (hcd < 0) {
		fail("cannot open the firmware file");
	}
	uart = open(tty, O_RDWR | O_NOCTTY);
	if (uart < 0) {
		fail("cannot open the UART");
	}

	tcflush(uart, TCIOFLUSH);
	tcgetattr(uart, &tio);
	cfmakeraw(&tio);
	tio.c_cflag |= CRTSCTS;
	tcsetattr(uart, TCSANOW, &tio);
	tcflush(uart, TCIOFLUSH);
	set_speed(B115200);

	if (!reset_until_answered(RESET_AT_POWER_ON_MS)) {
		fail("the chip does not answer at 115200 (is the radio switched on?)");
	}
	if (for_download && fast) {
		change_baud_rate(rate, fast);
	}
	if (!command(DOWNLOAD_MINIDRIVER, sizeof(DOWNLOAD_MINIDRIVER), COMMAND_MS)) {
		fail("the chip did not take the minidriver command");
	}
	if (tosleep_us > 0) {
		usleep((useconds_t)tosleep_us);
	}
	int records = download(hcd);
	close(hcd);

	// The new firmware starts at 115200, whatever the minidriver ran at.
	if (for_download) {
		set_speed(B115200);
	}
	long launched = now_ms();
	if (!reset_until_answered(RESET_AFTER_LAUNCH_MS)) {
		fail("the chip did not come back after the firmware was launched (the wrong firmware for it?)");
	}
	long ready = now_ms();

	if (fast) {
		change_baud_rate(rate, fast);
	}
	unsigned char bdaddr[] = {0x01, 0x01, 0xfc, 0x06, 0, 0, 0, 0, 0, 0};
	for (int i = 0; i < 6; i++) {
		bdaddr[4 + i] = (unsigned char)addr[5 - i]; // least significant byte first
	}
	if (!command(bdaddr, sizeof(bdaddr), COMMAND_MS)) {
		fail("the chip did not take the address");
	}
	if (lpm && !command(WRITE_SLEEP_MODE, sizeof(WRITE_SLEEP_MODE), COMMAND_MS)) {
		fail("the chip did not take the sleep mode");
	}
	if (hci) {
		int disc = N_HCI;
		if (ioctl(uart, TIOCSETD, &disc) < 0) {
			fail("cannot set the HCI line discipline");
		}
		if (ioctl(uart, HCIUARTSETPROTO, HCI_UART_H4) < 0) {
			fail("cannot set the H4 protocol");
		}
	}
	fprintf(stderr,
			"sonix_btattach: %d records in %ld ms, the chip back %ld ms after the launch, hci0 handed over %ld ms "
			"after the start\n",
			records, launched - began, ready - launched, now_ms() - began);

	if (!hci) {
		return 0;
	}
	// Holding the line is the whole job from here on.
	for (;;) {
		pause();
	}
}
