#include "evdevinfo.h"

#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// A sysfs attribute, newline taken off. False when it cannot be read.
static bool read_attr(const char *dir, const char *attr, char *out, size_t size) {
	char path[160];
	if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, attr) >= sizeof(path)) {
		return false;
	}
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	ssize_t n = read(fd, out, size - 1);
	close(fd);
	if (n < 0) {
		return false;
	}
	out[n] = '\0';
	out[strcspn(out, "\n")] = '\0';
	return true;
}

// A bit of a sysfs bitmap. The kernel prints it as hex words, the highest
// first and the empty high ones left out ("b", or "1 0 0 b"), so bits below
// 32 are always in the last word.
static bool low_bit(const char *bitmap, int bit) {
	const char *last = strrchr(bitmap, ' ');
	last = last ? last + 1 : bitmap;
	return (strtoull(last, NULL, 16) >> bit) & 1ULL;
}

static bool from_sysfs(const char *node, evdev_info_t *info) {
	const char *base = strrchr(node, '/');
	base = base ? base + 1 : node;
	if (strncmp(base, "event", 5) != 0) {
		return false;
	}
	char dir[96];
	if ((size_t)snprintf(dir, sizeof(dir), "/sys/class/input/%s/device", base) >= sizeof(dir)) {
		return false;
	}
	// All three or none: a device described by halves would be judged on
	// what is missing.
	char ev[160], props[160];
	if (!read_attr(dir, "name", info->name, sizeof(info->name)) || !read_attr(dir, "capabilities/ev", ev, sizeof(ev)) ||
		!read_attr(dir, "properties", props, sizeof(props))) {
		return false;
	}
	info->abs = low_bit(ev, EV_ABS);
	info->direct = low_bit(props, INPUT_PROP_DIRECT);
	return true;
}

static bool input_bit(const unsigned long *bits, int bit) {
	return (bits[bit / (8 * (int)sizeof(long))] >> (bit % (8 * (int)sizeof(long)))) & 1UL;
}

static bool from_node(const char *node, evdev_info_t *info) {
	int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	unsigned long types[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
	unsigned long props[(INPUT_PROP_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
	if (ioctl(fd, EVIOCGNAME(sizeof(info->name) - 1), info->name) < 0) {
		info->name[0] = '\0';
	}
	info->abs = ioctl(fd, EVIOCGBIT(0, sizeof(types)), types) >= 0 && input_bit(types, EV_ABS);
	info->direct = ioctl(fd, EVIOCGPROP(sizeof(props)), props) >= 0 && input_bit(props, INPUT_PROP_DIRECT);
	close(fd);
	return true;
}

bool evdev_info(const char *node, evdev_info_t *info) {
	memset(info, 0, sizeof(*info));
	// The device node first: sysfs can list an input device a moment before
	// mdev has made its /dev entry, and a node that cannot be opened is no use.
	if (access(node, R_OK) != 0) {
		return false;
	}
	if (from_sysfs(node, info)) {
		return true;
	}
	memset(info, 0, sizeof(*info));
	return from_node(node, info);
}
