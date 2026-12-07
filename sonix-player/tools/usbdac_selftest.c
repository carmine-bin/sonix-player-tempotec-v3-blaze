// Host self-check for USB DAC gadget setup/teardown (src/system/audio/usbdac.c).
//
// Exercises gadget_build() and gadget_teardown() against a fake configfs tree
// to verify:
//   * VID/PID are written explicitly on every entry (0x22E1:0xF008 on Blaze,
//     0x32BB:0x0004 on HiBy models), never inheriting mass-storage's 0x0101;
//   * previous mass_storage.0 symlink is removed and uac_sa.a linked;
//   * usbaudio_force_sink() is called on every gadget_build();
//   * repeated ON -> OFF -> ON cycles preserve clean VID/PID every time.

#define _GNU_SOURCE 1

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/device/sysinfo.h"

static char root[256];
static int sink_calls;

static void rooted(char *out, size_t size, const char *path) {
	if (strncmp(path, "/sys/", 5) == 0 || strncmp(path, "/proc/", 6) == 0) {
		snprintf(out, size, "%s%s", root, path);
	} else {
		snprintf(out, size, "%s", path);
	}
}

static int fake_open(const char *path, int flags, ...) {
	char p[512];
	rooted(p, sizeof(p), path);
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode_t mode = (mode_t)va_arg(ap, int);
		va_end(ap);
		return open(p, flags, mode);
	}
	return open(p, flags);
}

static FILE *fake_fopen(const char *path, const char *mode) {
	char p[512];
	rooted(p, sizeof(p), path);
	return fopen(p, mode);
}

static DIR *fake_opendir(const char *path) {
	char p[512];
	rooted(p, sizeof(p), path);
	return opendir(p);
}

static int fake_stat(const char *path, struct stat *st) {
	char p[512];
	rooted(p, sizeof(p), path);
	return stat(p, st);
}

static int fake_lstat(const char *path, struct stat *st) {
	char p[512];
	rooted(p, sizeof(p), path);
	return lstat(p, st);
}

static int fake_mkdir(const char *path, mode_t mode) {
	char p[512];
	rooted(p, sizeof(p), path);
	return mkdir(p, mode);
}

static int fake_rmdir(const char *path) {
	char p[512];
	rooted(p, sizeof(p), path);
	return rmdir(p);
}

static int fake_unlink(const char *path) {
	char p[512];
	rooted(p, sizeof(p), path);
	return unlink(p);
}

static int fake_symlink(const char *target, const char *linkpath) {
	char t[512], l[512];
	rooted(t, sizeof(t), target);
	rooted(l, sizeof(l), linkpath);
	return symlink(t, l);
}

static int fake_access(const char *path, int mode) {
	char p[512];
	rooted(p, sizeof(p), path);
	return access(p, mode);
}

static int fake_usleep(useconds_t usec) {
	(void)usec;
	return 0;
}

static int fake_system(const char *cmd) {
	(void)cmd;
	return 0;
}

#define open fake_open
#define fopen fake_fopen
#define opendir fake_opendir
#define stat(p, s) fake_stat((p), (s))
#define lstat(p, s) fake_lstat((p), (s))
#define mkdir fake_mkdir
#define rmdir fake_rmdir
#define unlink fake_unlink
#define symlink fake_symlink
#define access fake_access
#define usleep fake_usleep
#define system fake_system
#include "src/system/audio/usbdac.c"
#undef open
#undef fopen
#undef opendir
#undef stat
#undef lstat
#undef mkdir
#undef rmdir
#undef unlink
#undef symlink
#undef access
#undef usleep
#undef system

// --- stubs ---

static const sysinfo_model_t BLAZE = {
	.name = "TempoTec V3 Blaze",
	.dac_vid = "0x22E1",
	.dac_pid = "0xF008",
	.dac_manufacturer = "TempoTec",
};
static const sysinfo_model_t R3PII = {
	.name = "HiBy R3 Pro II",
};
static const sysinfo_model_t *cur_model = &BLAZE;

const sysinfo_model_t *sysinfo_model(void) { return cur_model; }
const char *usb_product(void) { return cur_model == &BLAZE ? "TempoTec V3 Blaze" : "R3 Pro II"; }
bool usbaudio_force_sink(void) {
	sink_calls++;
	return true;
}
void audio_stop(void) {}
bool audio_external_begin_latency(int r, int c, int b, int m) { (void)r, (void)c, (void)b, (void)m; return false; }
void audio_external_effects(bool on) { (void)on; }
int audio_external_write(const void *p, int f) { (void)p; return f; }
void audio_external_end(void) {}
void set_dac_dop(int on) { (void)on; }
bool config_get_bool(const char *s, const char *k, bool fb) { (void)s, (void)k; return fb; }
void config_set_bool(const char *s, const char *k, bool v) { (void)s, (void)k, (void)v; }
long config_get_int(const char *s, const char *k, long fb) { (void)s, (void)k; return fb; }
bool config_save(void) { return true; }
const char *tr(const char *k) { return k; }
bool axpcharge_cable_policy(void) { return true; }
void power_set_charging_allowed(bool on) { (void)on; }
void system_suppress_charging(bool on) { (void)on; }
void usb_set_dac_mode(bool on) { (void)on; }

static void mkpath(const char *rel) {
	char full[512];
	snprintf(full, sizeof(full), "%s%s", root, rel);
	for (char *p = full + strlen(root) + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(full, 0755);
			*p = '/';
		}
	}
	mkdir(full, 0755);
}

static void put_file(const char *rel, const char *val) {
	char full[512];
	snprintf(full, sizeof(full), "%s%s", root, rel);
	FILE *f = fopen(full, "w");
	assert(f);
	fputs(val, f);
	fclose(f);
}

static void expect_file(const char *rel, const char *want) {
	char full[512], got[128] = "";
	snprintf(full, sizeof(full), "%s%s", root, rel);
	FILE *f = fopen(full, "r");
	assert(f);
	if (fgets(got, sizeof(got), f)) {
		got[strcspn(got, "\r\n")] = '\0';
	}
	fclose(f);
	if (strcmp(got, want) != 0) {
		fprintf(stderr, "FAIL %s: got '%s', expected '%s'\n", rel, got, want);
		exit(1);
	}
}

static void seed_storage_gadget(void) {
	mkpath("/sys/kernel/config/usb_gadget/android0/functions/mass_storage.0");
	mkpath("/sys/kernel/config/usb_gadget/android0/strings/0x409");
	mkpath("/sys/kernel/config/usb_gadget/android0/configs/c.1/strings/0x409");
	mkpath("/sys/class/udc/13500000.otg_new");
	put_file("/sys/kernel/config/usb_gadget/android0/idVendor", "0x32BB");
	put_file("/sys/kernel/config/usb_gadget/android0/idProduct", "0x0101");
	put_file("/sys/kernel/config/usb_gadget/android0/bDeviceClass", "0x00");
	put_file("/sys/kernel/config/usb_gadget/android0/bDeviceSubClass", "0x00");
	put_file("/sys/kernel/config/usb_gadget/android0/bDeviceProtocol", "0x00");
	put_file("/sys/kernel/config/usb_gadget/android0/bcdUSB", "0x0200");
	put_file("/sys/kernel/config/usb_gadget/android0/bcdDevice", "0x0100");
	put_file("/sys/kernel/config/usb_gadget/android0/UDC", "13500000.otg_new");
	put_file("/sys/kernel/config/usb_gadget/android0/strings/0x409/manufacturer", "HiBy");
	put_file("/sys/kernel/config/usb_gadget/android0/strings/0x409/product", "TempoTec V3 Blaze");
	put_file("/sys/kernel/config/usb_gadget/android0/strings/0x409/serialnumber", "HiBy TempoTec V3 Blaze");
	put_file("/sys/kernel/config/usb_gadget/android0/configs/c.1/MaxPower", "500");
	put_file("/sys/kernel/config/usb_gadget/android0/configs/c.1/bmAttributes", "0x80");
	put_file("/sys/kernel/config/usb_gadget/android0/configs/c.1/strings/0x409/configuration", "storage");

	char tgt[512], lnk[512];
	snprintf(tgt, sizeof(tgt), "%s/sys/kernel/config/usb_gadget/android0/functions/mass_storage.0", root);
	snprintf(lnk, sizeof(lnk), "%s/sys/kernel/config/usb_gadget/android0/configs/c.1/mass_storage.0", root);
	unlink(lnk);
	assert(symlink(tgt, lnk) == 0);
}

int main(int argc, char **argv) {
	snprintf(root, sizeof(root), "%s/usbdac-XXXXXX", argc > 1 ? argv[1] : "/tmp");
	assert(mkdtemp(root));

	// Simulate Blaze storage gadget already bound, then enter DAC mode twice.
	cur_model = &BLAZE;
	for (int cycle = 0; cycle < 2; cycle++) {
		seed_storage_gadget();
		int before = sink_calls;
		assert(gadget_build());
		assert(sink_calls == before + 1);
		expect_file("/sys/kernel/config/usb_gadget/android0/idVendor", "0x22E1");
		expect_file("/sys/kernel/config/usb_gadget/android0/idProduct", "0xF008");
		expect_file("/sys/kernel/config/usb_gadget/android0/strings/0x409/manufacturer", "TempoTec");
		expect_file("/sys/kernel/config/usb_gadget/android0/UDC", "13500000.otg_new");
		char ms_link[512], uac_link[512];
		snprintf(ms_link, sizeof(ms_link), "%s/sys/kernel/config/usb_gadget/android0/configs/c.1/mass_storage.0", root);
		snprintf(uac_link, sizeof(uac_link), "%s/sys/kernel/config/usb_gadget/android0/configs/c.1/uac_sa.a", root);
		struct stat st;
		assert(lstat(ms_link, &st) != 0);
		assert(lstat(uac_link, &st) == 0 && S_ISLNK(st.st_mode));
		gadget_teardown();
		expect_file("/sys/kernel/config/usb_gadget/android0/UDC", "");
	}

	// HiBy model uses 0x32BB:0x0004 (distinct from storage's 0x0101).
	cur_model = &R3PII;
	seed_storage_gadget();
	assert(gadget_build());
	expect_file("/sys/kernel/config/usb_gadget/android0/idVendor", "0x32BB");
	expect_file("/sys/kernel/config/usb_gadget/android0/idProduct", "0x0004");
	expect_file("/sys/kernel/config/usb_gadget/android0/strings/0x409/manufacturer", "HiBy");
	gadget_teardown();

	char cmd[300];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	int rc = system(cmd);
	(void)rc;
	printf("usbdac_selftest: ok\n");
	return 0;
}
