#ifndef EVDEVINFO_H
#define EVDEVINFO_H

#include <stdbool.h>

// What an input event node says about itself, without keeping it open.
//
// Opening a /dev/input/eventN only to ask its name is not free: closing it
// detaches the reader from the evdev, and the kernel waits a whole RCU grace
// period for that, about 20 ms on the Blaze (and the open about 10 more). The
// start used to do it nine times on the interface thread -- three nodes each
// for the touch panel, the buttons and the headset remote -- a quarter of a
// second of waiting before the first frame. The kernel publishes the same
// facts in sysfs (/sys/class/input/eventN/device/: name, capabilities/ev,
// properties), and a read there costs half a millisecond.
//
// Sysfs first; the node itself, as before, when sysfs does not describe it.
// False when the node does not exist or cannot be opened.
typedef struct {
	char name[128]; // EVIOCGNAME, "" when it has none
	bool abs;		// reports absolute axes (EV_ABS)
	bool direct;	// on a screen, not a pad (INPUT_PROP_DIRECT)
} evdev_info_t;

bool evdev_info(const char *node, evdev_info_t *info);

#endif
