#!/bin/sh
# Fast parallelized driver, display-first, userdata & async-audio init for TempoTec V3 Blaze.

# Start mounting UBIFS userdata (/dev/mtd6) immediately in the background;
# it needs no .ko modules and overlaps its ~210 ms attach/recovery with insmod.
#
# Once it is mounted (not before: both read the same NAND, and S21 waits on
# the mount), the same worker warms the page cache with what sonix_player
# reads off the squashfs before its first frame, at nice 19 while the modules
# below sleep through the panel and touch resets: the executable whole (its
# 4.4 MB of code it reads and pins after the first frame anyway; the 2.5 MB of
# icons and tables behind it only sit in reclaimable cache), libasound and
# libm, and of the two UI fonts the parts FreeType reads for
# Latin text -- the first 256 KB (CFF header, charset, the glyph offset index,
# glyphs 0-1000) and the last 256 KB (Private dict, cmap, hmtx, GPOS/GSUB) --
# not the 6 MB of CJK glyphs between. The player then faults those pages in
# from RAM instead of decompressing LZO blocks on its own critical path.
# Only reads. `touch /usr/data/.sonix_no_prefetch` turns it off to compare boots.
touch /tmp/.userdata_mounting
(
	mount_ubifs.sh userdata /usr/data/
	rm -f /tmp/.userdata_mounting
	[ -e /usr/data/.sonix_no_prefetch ] && exit 0
	exec nice -n 19 sh -c '
		cat /usr/bin/sonix_player /usr/lib/libasound.so.2 /lib/libm.so.6
		for f in /usr/resource/sonix/fonts/default.otf /usr/resource/sonix/fonts/bold.otf; do
			head -c 262144 "$f"
			tail -c 262144 "$f"
		done
	' </dev/null >/dev/null 2>&1
) &

# Core platform + PMIC (LCD regulators come from axp2101).
. ./utils.sh
. ./rmem_manager.sh
. ./soc_utils.sh
. ./soc_gpio.sh
. ./soc_i2c.sh
( . ./i2c_gpio_add.sh )
. ./axp2101.sh

# Bring up the backlight and LCD panel FIRST so the screen turns on ~300 ms
# earlier right after pressing power.
. ./soc_pwm.sh
. ./pwm_backlight.sh
. ./soc_fb.sh
. ./lcd_st77903_8bit.sh

# Goodix touch sleeps ~200 ms in Guitar reset; run it in parallel with SD card
# controller, battery fuel gauge, and physical keys, then wait for touch only.
( . ./gt9xx_touch.sh ) &
TOUCH_PID=$!

. ./soc_msc.sh
. ./cw2015.sh
( . ./keyboard_gpio_add.sh )
. ./soc_adc.sh
. ./keyboard_adc.sh

# Start the audio stack (HBC3000 FPGA ~400 ms, AK4493, sound card) + LEDs in
# the background right now so rcS reaches sonix_player ~550 ms earlier.
# audio_init() waits on /tmp/.audio_loading if it ever gets there first.
touch /tmp/.audio_loading
(
	cd /module_driver
	( . ./sa_sound_hbc3000.sh ) &
	HBC_PID=$!
	. ./soc_aic.sh
	. ./sa_sound_switch.sh
	. ./codec_ak4493_dual.sh
	( . ./leds_sgm31324_add.sh ) &
	LED_PID=$!
	. ./sa_config.sh
	. ./sa_hgl_dma.sh
	. ./sau.sh
	. ./soc_efuse.sh
	. ./tcs1421.sh
	wait $HBC_PID
	. ./x1600_tempotec_v3a_sound_card.sh
	wait $LED_PID
	rm -f /tmp/.audio_loading
) </dev/null >/dev/null 2>&1 &

wait $TOUCH_PID

# Defer the 1.4 MB Wi-Fi driver (cywdhd.ko, ~610 ms kernel SDIO init) + MAC
# setup until after sonix_player has painted its first frame (~1.8 s later),
# so kernel-mode SDIO/workqueue threads never steal CPU from the single-core
# X1600 during UI boot. wifi.c waits on /tmp/.wifi_loading if Wi-Fi is enabled.
touch /tmp/.wifi_loading
nice -n 19 sh -c '
	sleep 1.8
	cd /module_driver
	. ./cywdhd.sh
	while [ -e /tmp/.userdata_mounting ]; do
		sleep 0.02
	done
	/etc/init.d/S43wifi_bcm_init_config start_bg
	rm -f /tmp/.wifi_loading
' </dev/null >/dev/null 2>&1 &
