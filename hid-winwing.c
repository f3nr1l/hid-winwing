// SPDX-License-Identifier: GPL-2.0

/*
 * HID driver for WinWing Orion 2 throttle / Fighter flight stick (BC2A) / Combat throttle (B940)
 *
 * Copyright (c) 2023 Ivan Gorinov
 */

#include <linux/device.h>
#include <linux/hid.h>
#include <linux/hidraw.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>

#define MAX_REPORT 16

/*
 * Vendor output report (report ID 2, 14 bytes):
 *
 *	[0] report ID	[1] device	[2] family	[3..4] zero
 *	[5] payload length	[6] opcode	[7..] arguments
 *
 * A device echoes an accepted report back on the vendor input report with bit
 * 0x10 set in the family byte, and silently drops what it does not recognize.
 *
 * Sending the generic id (device 0x01, family 0x00) makes every controller
 * answer with its own id, which is how the pairs below were obtained.
 */
#define WINWING_REPORT_ID	0x02
#define WINWING_REPORT_LEN	14

#define WINWING_OP_SET_LEDX	0x49	/* arguments: LED index, value */
#define WINWING_SET_LEDX_LEN	3

/*
 * Each URSA MINOR stick exposes two controllers on the same endpoint: the
 * stick body, which carries the motor, and a separate lighting controller.
 * The stick body is addressed by a device number derived from the product ID
 * (low byte minus 0x20), giving 0x07/0x08 for the Civil pair, 0x09/0x0a for
 * Fighter and 0x0b/0x0c for Space. The lighting controller answers on a fixed
 * id, the same one on either hand.
 * URSA MINOR Combat throttle (PID B940) addresses left/right throttle sticks
 * using fixed device addresses (L=>0x04, R=>0x08).
 */
#define URSA_STICK_FAMILY	0xbf
#define URSA_COMBAT_DEVICEL	0x04
#define URSA_COMBAT_DEVICER	0x08
#define URSA_COMBAT_INDEXL	0x0e
#define URSA_COMBAT_INDEXR	0x10
#define URSA_COMBAT_FAMILY	0xb9
#define URSA_LIGHT_DEVICE	0x20
#define URSA_LIGHT_FAMILY	0xbb

#define ORION2_LIGHT_DEVICE	0x60
#define ORION2_LIGHT_FAMILY	0xbe

/* Grip with a rumble motor and more than 32 buttons */
#define WINWING_GRIP15		BIT(0)
/* Single-motor stick, one USB device per hand */
#define WINWING_URSA_MINOR	BIT(1)
/* Combat throttle */
#define WINWING_URSA_COMBAT	BIT(2)

struct winwing_led {
	struct led_classdev cdev;
	struct hid_device *hdev;
	int number;
};

struct winwing_led_info {
	int number;
	int max_brightness;
	const char *led_name;
};

static const struct winwing_led_info orion2_led_info[] = {
	{ 0, 255, "backlight" },
	{ 1, 1, "a-a" },
	{ 2, 1, "a-g" },
};

/*
 * The URSA MINOR sticks have a single monochrome backlight. The a-a and a-g
 * indicators of the Orion 2 belong to an F/A-18 throttle panel and have no
 * counterpart here.
 */
static const struct winwing_led_info ursa_led_info[] = {
	{ 0, 255, "backlight" },
};

#define WINWING_MAX_LEDS ARRAY_SIZE(orion2_led_info)

struct winwing_drv_data {
	struct hid_device *hdev;
	__u8 *report_buf;
	struct mutex lock;
	unsigned long quirks;
	int map_more_buttons;
	unsigned int num_leds;
	__u8 led_device;
	__u8 led_family;

	/* Force feedback */
	__u8 *report_rumble;
	struct work_struct rumble_work;
	atomic_t rumble_level;	/* requested, set from atomic context */
	__u8 rumble_sent;	/* last value sent, owned by rumble_work */
	__u8 rumble_device;

	struct winwing_led leds[];
};

/* Device number of the stick body, see URSA_STICK_FAMILY above */
static inline __u8 winwing_ursa_device(__u16 product)
{
	/* for combat throttle, use left lever rumble.. */
	return 0xb940==product ? URSA_COMBAT_DEVICEL : (product & 0xff) - 0x20;
}

/*
 * Build a vendor report addressed to one controller and send it. The caller
 * owns @buf and any serialization it needs.
 */
static int winwing_send_set_ledx(struct hid_device *hdev, __u8 *buf,
		__u8 device, __u8 family, __u8 index, __u8 value)
{
	memset(buf, 0, WINWING_REPORT_LEN);

	buf[0] = WINWING_REPORT_ID;
	buf[1] = device;
	buf[2] = family;
	buf[5] = WINWING_SET_LEDX_LEN;
	buf[6] = WINWING_OP_SET_LEDX;
	buf[7] = index;
	buf[8] = value;

	return hid_hw_output_report(hdev, buf, WINWING_REPORT_LEN);
}

static int winwing_led_write(struct led_classdev *cdev,
		enum led_brightness br)
{
	struct winwing_led *led = (struct winwing_led *) cdev;
	struct winwing_drv_data *data = hid_get_drvdata(led->hdev);
	int ret;

	mutex_lock(&data->lock);

	ret = winwing_send_set_ledx(led->hdev, data->report_buf,
			data->led_device, data->led_family,
			led->number, br);

	mutex_unlock(&data->lock);

	return ret;
}

static int winwing_init_led(struct hid_device *hdev,
		struct input_dev *input)
{
	const struct winwing_led_info *table;
	struct winwing_drv_data *data;
	struct winwing_led *led;
	int ret = 0;
	unsigned int i;

	data = hid_get_drvdata(hdev);

	if (!data)
		return -EINVAL;

	data->report_buf = devm_kmalloc(&hdev->dev, MAX_REPORT, GFP_KERNEL);

	if (!data->report_buf)
		return -ENOMEM;

	if (data->quirks & WINWING_URSA_COMBAT)
		return ret;

	if (data->quirks & WINWING_URSA_MINOR) {
		table = ursa_led_info;
		data->num_leds = ARRAY_SIZE(ursa_led_info);
		data->led_device = URSA_LIGHT_DEVICE;
		data->led_family = URSA_LIGHT_FAMILY;
	} else {
		table = orion2_led_info;
		data->num_leds = ARRAY_SIZE(orion2_led_info);
		data->led_device = ORION2_LIGHT_DEVICE;
		data->led_family = ORION2_LIGHT_FAMILY;
	}

	for (i = 0; i < data->num_leds; i += 1) {
		const struct winwing_led_info *info = &table[i];

		led = &data->leds[i];
		led->hdev = hdev;
		led->number = info->number;
		led->cdev.max_brightness = info->max_brightness;
		led->cdev.brightness_set_blocking = winwing_led_write;
		led->cdev.flags = LED_HW_PLUGGABLE;
		led->cdev.name = devm_kasprintf(&hdev->dev, GFP_KERNEL,
						"%s::%s",
						dev_name(&input->dev),
						info->led_name);

		if (!led->cdev.name)
			return -ENOMEM;

		ret = devm_led_classdev_register(&hdev->dev, &led->cdev);
		if (ret)
			return ret;
	}

	return ret;
}

static int winwing_map_button(int button, int map_more_buttons)
{
	if (button < 1)
		return KEY_RESERVED;

	if (button > 112)
		return KEY_RESERVED;

	if (button <= 16) {
		/*
		 * Grip buttons [1 .. 16] are mapped to
		 * key codes BTN_TRIGGER .. BTN_DEAD
		 */
		return (button - 1) + BTN_JOYSTICK;
	}

	if (button >= 65) {
		/*
		 * Base buttons [65 .. 112] are mapped to
		 * key codes BTN_TRIGGER_HAPPY17 .. KEY_MAX
		 */
		return (button - 65) + BTN_TRIGGER_HAPPY17;
	}

	if (!map_more_buttons) {
		/*
		 * Not mapping numbers [33 .. 64] which
		 * are not assigned to any real buttons
		 */
		if (button >= 33)
			return KEY_RESERVED;
		/*
		 * Grip buttons [17 .. 32] are mapped to
		 * BTN_TRIGGER_HAPPY1 .. BTN_TRIGGER_HAPPY16
		 */
		return (button - 17) + BTN_TRIGGER_HAPPY1;
	}

	if (button >= 49) {
		/*
		 * Grip buttons [49 .. 64] are mapped to
		 * BTN_TRIGGER_HAPPY1 .. BTN_TRIGGER_HAPPY16
		 */
		return (button - 49) + BTN_TRIGGER_HAPPY1;
	}

	/*
	 * Grip buttons [17 .. 44] are mapped to
	 * key codes KEY_MACRO1 .. KEY_MACRO28;
	 * also mapping numbers [45 .. 48] which
	 * are not assigned to any real buttons.
	 */
	return (button - 17) + KEY_MACRO1;
}


static int winwing_input_mapping(struct hid_device *hdev,
	struct hid_input *hi, struct hid_field *field, struct hid_usage *usage,
	unsigned long **bit, int *max)
{
	struct winwing_drv_data *data;
	int code = KEY_RESERVED;
	int button = 0;

	data = hid_get_drvdata(hdev);

	if (!data)
		return -EINVAL;

	if ((usage->hid & HID_USAGE_PAGE) != HID_UP_BUTTON)
		return 0;

	if (field->application != HID_GD_JOYSTICK)
		return 0;

	/* Button numbers start with 1 */
	button = usage->hid & HID_USAGE;

	code = winwing_map_button(button, data->map_more_buttons);

	hid_map_usage(hi, usage, bit, max, EV_KEY, code);

	return 1;
}

/*
 * If x <= 0, return 0;
 * if x is in [1 .. 65535], return a value in [1 .. 255]
 */
static inline __u8 winwing_convert_magnitude(int x)
{
	if (x < 1)
		return 0;

	return ((x * 255) >> 16) + 1;
}

static void winwing_rumble_work(struct work_struct *work)
{
	struct winwing_drv_data *data = container_of(work,
			struct winwing_drv_data, rumble_work);
	__u8 family, index, level;
	int ret;

	level = atomic_read(&data->rumble_level);
	if (level == data->rumble_sent)
		return;

	/*
	 * The motor is driven by the same opcode as the lights, on index 0 of
	 * the stick body rather than of the lighting controller.
	 */
    family = data->quirks & WINWING_URSA_COMBAT ? URSA_COMBAT_FAMILY : URSA_STICK_FAMILY;
	index = data->quirks & WINWING_URSA_COMBAT ? URSA_COMBAT_INDEXL : 0;
	ret = winwing_send_set_ledx(data->hdev, data->report_rumble,
			data->rumble_device, family, index, level);
	if (ret < 0) {
		hid_err(data->hdev, "rumble error %d\n", ret);
		return;
	}

	data->rumble_sent = level;
}

static int winwing_play_effect(struct input_dev *dev, void *context,
		struct ff_effect *effect)
{
	/*
	 * Do not use @context: ff-memless owns it and frees it in
	 * input_ff_destroy(). The driver data is recovered through the input
	 * device instead (HID sets input_set_drvdata(input, hdev)). See
	 * winwing_init_ff().
	 */
	struct hid_device *hdev = input_get_drvdata(dev);
	struct winwing_drv_data *data = hid_get_drvdata(hdev);
	int magnitude;

	if (effect->type != FF_RUMBLE)
		return 0;

	/*
	 * The stick has a single motor, so both magnitudes drive it and the
	 * stronger one wins.
	 */
	magnitude = max(effect->u.rumble.strong_magnitude,
			effect->u.rumble.weak_magnitude);

	atomic_set(&data->rumble_level, winwing_convert_magnitude(magnitude));

	/*
	 * Called with the input device spinlock held, so the report cannot be
	 * sent from here.
	 */
	schedule_work(&data->rumble_work);

	return 0;
}

static int winwing_init_ff(struct hid_device *hdev,
		struct hid_input *hidinput)
{
	struct winwing_drv_data *data = hid_get_drvdata(hdev);

	if (!data)
		return -EINVAL;

	data->report_rumble = devm_kzalloc(&hdev->dev, MAX_REPORT, GFP_KERNEL);
	if (!data->report_rumble)
		return -ENOMEM;

	data->rumble_device = winwing_ursa_device(hdev->product);

	input_set_capability(hidinput->input, EV_FF, FF_RUMBLE);

	/*
	 * Pass NULL, not @data: ff-memless takes ownership of the pointer and
	 * frees it in input_ff_destroy() at teardown. @data is allocated with
	 * devm_kzalloc (so it must not be freed) and also holds data->leds[],
	 * so handing it to ff-memless caused an invalid-free and double-free
	 * (KASAN: invalid-free in input_ff_destroy) on hot-unplug, rmmod and
	 * suspend. winwing_play_effect() recovers data from the input device.
	 */
	return input_ff_create_memless(hidinput->input, NULL,
			winwing_play_effect);
}

static int winwing_probe(struct hid_device *hdev,
		const struct hid_device_id *id)
{
	struct winwing_drv_data *data;
	size_t data_size = struct_size(data, leds, WINWING_MAX_LEDS);
	int ret;

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "parse failed\n");
		return ret;
	}

	data = devm_kzalloc(&hdev->dev, data_size, GFP_KERNEL);

	if (!data)
		return -ENOMEM;

	data->hdev = hdev;
	data->quirks = id->driver_data;
	data->map_more_buttons = data->quirks & WINWING_GRIP15;

	hid_set_drvdata(hdev, data);

	mutex_init(&data->lock);
	INIT_WORK(&data->rumble_work, winwing_rumble_work);

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT);
	if (ret) {
		hid_err(hdev, "hw start failed\n");
		return ret;
	}

	return 0;
}

static void winwing_remove(struct hid_device *hdev)
{
	struct winwing_drv_data *data = hid_get_drvdata(hdev);

	if (data)
		cancel_work_sync(&data->rumble_work);

	hid_hw_stop(hdev);
}

static int winwing_input_configured(struct hid_device *hdev,
		struct hid_input *hidinput)
{
	struct winwing_drv_data *data = hid_get_drvdata(hdev);
	int ret;

	ret = winwing_init_led(hdev, hidinput->input);

	if (ret)
		hid_err(hdev, "led init failed\n");

	if (data && (data->quirks & WINWING_URSA_MINOR)) {
		int ff = winwing_init_ff(hdev, hidinput);

		if (ff)
			hid_err(hdev, "force feedback init failed\n");
	}

	return ret;
}

static const struct hid_device_id winwing_devices[] = {
	{ HID_USB_DEVICE(0x4098, 0xbd65),      /* TGRIP-15E  */
	  .driver_data = WINWING_GRIP15 },
	{ HID_USB_DEVICE(0x4098, 0xbd64),      /* TGRIP-15EX */
	  .driver_data = WINWING_GRIP15 },
	{ HID_USB_DEVICE(0x4098, 0xbe68),      /* TGRIP-16EX */
	  .driver_data = 0 },
	{ HID_USB_DEVICE(0x4098, 0xbe62),      /* TGRIP-18   */
	  .driver_data = 0 },
	{ HID_USB_DEVICE(0x4098, 0xbc2a),      /* URSA MINOR Fighter R */
	  .driver_data = WINWING_GRIP15 | WINWING_URSA_MINOR },
	{ HID_USB_DEVICE(0x4098, 0xbc29),      /* URSA MINOR Fighter L */
	  .driver_data = WINWING_GRIP15 | WINWING_URSA_MINOR },
	{ HID_USB_DEVICE(0x4098, 0xb940),      /* URSA MINOR Combat Throttle */
	  .driver_data = WINWING_GRIP15 | WINWING_URSA_MINOR | WINWING_URSA_COMBAT },
	{}
};

MODULE_DEVICE_TABLE(hid, winwing_devices);

static struct hid_driver winwing_driver = {
	.name = "winwing",
	.id_table = winwing_devices,
	.input_configured = winwing_input_configured,
	.input_mapping = winwing_input_mapping,
	.probe = winwing_probe,
	.remove = winwing_remove,
};
module_hid_driver(winwing_driver);

MODULE_DESCRIPTION("HID driver for WinWing Orion 2 throttle and URSA MINOR sticks/throttles");
MODULE_LICENSE("GPL");
