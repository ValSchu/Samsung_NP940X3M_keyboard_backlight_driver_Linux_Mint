// SPDX-License-Identifier: GPL-2.0-only
#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/errno.h>
#include <linux/i8042.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/serio.h>
#include <linux/slab.h>
#include <linux/wmi.h>

#define DRIVER_NAME "np940x3m-kbd-backlight"
#define WM00_GUID "C16C47BA-50E3-444A-AF3A-B1C348380001"

#define SABI_WMI_BUFFER_SIZE 21
#define SABI_V3_MAIN_FUNCTION 0x5843
#define SABI_KBD_BACKLIGHT_COMMAND 0x78
#define SABI_KBD_BACKLIGHT_ENABLE 0xbb
#define SABI_KBD_BACKLIGHT_ENABLE_ARG 0xaa
#define SABI_KBD_BACKLIGHT_ENABLE_OK 0xdd
#define SABI_KBD_BACKLIGHT_ENABLE_ARG_OK 0xcc
#define SABI_KBD_BACKLIGHT_READ 0x81
#define SABI_KBD_BACKLIGHT_SET 0x82
#define KBD_BACKLIGHT_MAX_BRIGHTNESS 3

#define KEY_KBD_BACKLIGHT_KEYDOWN 0x2c
#define KEY_KBD_BACKLIGHT_KEYUP 0xac

struct np940x3m_backlight {
	struct wmi_device *wdev;
	struct led_classdev led;
	struct mutex lock;
	struct work_struct hotkey_work;
	bool filter_installed;
};

static struct np940x3m_backlight *active_backlight;

static const struct dmi_system_id np940x3m_dmi_ids[] = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "SAMSUNG ELECTRONICS CO., LTD."),
			DMI_MATCH(DMI_PRODUCT_NAME, "940X3M"),
			DMI_MATCH(DMI_BOARD_NAME, "NP940X3M-K03US"),
			DMI_MATCH(DMI_BIOS_VERSION, "P04AGE.048.170731.PS"),
		},
	},
	{}
};

static int np940x3m_sabi_call(struct np940x3m_backlight *backlight,
			      u8 data0, u8 data1, u8 *response0, u8 *response1)
{
	u8 request[SABI_WMI_BUFFER_SIZE] = {};
	struct acpi_buffer input = {
		.length = sizeof(request),
		.pointer = request,
	};
	struct acpi_buffer output = {
		.length = ACPI_ALLOCATE_BUFFER,
		.pointer = NULL,
	};
	union acpi_object *result;
	acpi_status status;

	request[0] = SABI_V3_MAIN_FUNCTION & 0xff;
	request[1] = SABI_V3_MAIN_FUNCTION >> 8;
	request[2] = SABI_KBD_BACKLIGHT_COMMAND;
	request[5] = data0;
	request[6] = data1;

	status = wmidev_evaluate_method(backlight->wdev, 0, 0, &input, &output);
	if (ACPI_FAILURE(status)) {
		dev_err(&backlight->wdev->dev,
			"WM00 backlight call failed: ACPI status 0x%x\n", status);
		return -EIO;
	}

	if (!output.pointer)
		return -EPROTO;

	result = output.pointer;
	if (result->type != ACPI_TYPE_BUFFER ||
	    result->buffer.length < 7) {
		dev_err(&backlight->wdev->dev,
			"WM00 returned an unexpected response\n");
		kfree(output.pointer);
		return -EPROTO;
	}

	if (result->buffer.pointer[4] != 0xaa) {
		dev_err(&backlight->wdev->dev,
			"WM00 returned completion 0x%02x\n",
			result->buffer.pointer[4]);
		kfree(output.pointer);
		return -EIO;
	}

	*response0 = result->buffer.pointer[5];
	*response1 = result->buffer.pointer[6];
	kfree(output.pointer);

	if (*response0 == 0xff) {
		dev_err(&backlight->wdev->dev,
			"firmware reports keyboard backlight command unsupported\n");
		return -EOPNOTSUPP;
	}

	return 0;
}

static int np940x3m_enable_backlight(struct np940x3m_backlight *backlight)
{
	u8 response0, response1;
	int err;

	err = np940x3m_sabi_call(backlight, SABI_KBD_BACKLIGHT_ENABLE,
				 SABI_KBD_BACKLIGHT_ENABLE_ARG,
				 &response0, &response1);
	if (err)
		return err;

	if (response0 != SABI_KBD_BACKLIGHT_ENABLE_OK ||
	    response1 != SABI_KBD_BACKLIGHT_ENABLE_ARG_OK) {
		dev_err(&backlight->wdev->dev,
			"unexpected keyboard backlight enable response 0x%02x 0x%02x\n",
			response0, response1);
		return -ENODEV;
	}

	return 0;
}

static int np940x3m_read_brightness(struct np940x3m_backlight *backlight,
				    u8 *brightness)
{
	u8 response1;
	int err;

	err = np940x3m_sabi_call(backlight, SABI_KBD_BACKLIGHT_READ, 0,
				 brightness, &response1);
	if (err)
		return err;

	if (*brightness > KBD_BACKLIGHT_MAX_BRIGHTNESS) {
		dev_err(&backlight->wdev->dev,
			"firmware returned invalid keyboard backlight level %u\n",
			*brightness);
		return -ERANGE;
	}

	return 0;
}

static int np940x3m_set_brightness_locked(struct np940x3m_backlight *backlight,
					  u8 brightness)
{
	u8 response0, response1, actual;
	int err;

	if (brightness > KBD_BACKLIGHT_MAX_BRIGHTNESS)
		return -EINVAL;

	err = np940x3m_sabi_call(backlight, SABI_KBD_BACKLIGHT_SET,
				 brightness, &response0, &response1);
	if (err)
		return err;

	err = np940x3m_read_brightness(backlight, &actual);
	if (err)
		return err;

	if (actual != brightness) {
		dev_err(&backlight->wdev->dev,
			"backlight level readback mismatch: requested %u, got %u\n",
			brightness, actual);
		return -EIO;
	}

	backlight->led.brightness = actual;
	return 0;
}

static int np940x3m_led_set_blocking(struct led_classdev *led,
				     enum led_brightness brightness)
{
	struct np940x3m_backlight *backlight =
		container_of(led, struct np940x3m_backlight, led);
	int err;

	mutex_lock(&backlight->lock);
	err = np940x3m_set_brightness_locked(backlight, brightness);
	mutex_unlock(&backlight->lock);

	return err;
}

static void np940x3m_hotkey_work(struct work_struct *work)
{
	struct np940x3m_backlight *backlight =
		container_of(work, struct np940x3m_backlight, hotkey_work);
	u8 brightness;
	int err;

	mutex_lock(&backlight->lock);
	brightness = backlight->led.brightness;
	if (brightness >= KBD_BACKLIGHT_MAX_BRIGHTNESS)
		brightness = 0;
	else
		brightness++;

	err = np940x3m_set_brightness_locked(backlight, brightness);
	mutex_unlock(&backlight->lock);

	if (err) {
		dev_err(&backlight->wdev->dev,
			"failed to change keyboard backlight from hotkey: %d\n",
			err);
		return;
	}

	led_classdev_notify_brightness_hw_changed(&backlight->led, brightness);
}

static bool np940x3m_i8042_filter(unsigned char data, unsigned char str,
				  struct serio *serio)
{
	struct np940x3m_backlight *backlight = READ_ONCE(active_backlight);
	static bool extended;

	if (!backlight || (str & I8042_STR_AUXDATA))
		return false;

	if (data == 0xe0) {
		extended = true;
		return true;
	}

	if (!extended)
		return false;

	extended = false;
	switch (data) {
	case KEY_KBD_BACKLIGHT_KEYDOWN:
		return true;
	case KEY_KBD_BACKLIGHT_KEYUP:
		schedule_work(&backlight->hotkey_work);
		return true;
	default:
		serio_interrupt(serio, 0xe0, 0);
		return false;
	}
}

static int np940x3m_resume(struct device *dev)
{
	struct np940x3m_backlight *backlight = dev_get_drvdata(dev);
	u8 brightness;
	int err;

	if (!backlight)
		return 0;

	mutex_lock(&backlight->lock);
	err = np940x3m_enable_backlight(backlight);
	if (!err)
		err = np940x3m_read_brightness(backlight, &brightness);
	if (!err)
		backlight->led.brightness = brightness;
	mutex_unlock(&backlight->lock);

	if (err) {
		dev_err(dev, "failed to restore keyboard backlight after resume: %d\n",
			err);
		return err;
	}

	led_classdev_notify_brightness_hw_changed(&backlight->led, brightness);
	return 0;
}

static const struct dev_pm_ops np940x3m_pm_ops = {
	.resume = np940x3m_resume,
	.restore = np940x3m_resume,
};

static int np940x3m_probe(struct wmi_device *wdev, const void *context)
{
	struct np940x3m_backlight *backlight;
	u8 brightness;
	int err;

	if (!dmi_check_system(np940x3m_dmi_ids))
		return -ENODEV;

	if (READ_ONCE(active_backlight))
		return -EBUSY;

	backlight = devm_kzalloc(&wdev->dev, sizeof(*backlight), GFP_KERNEL);
	if (!backlight)
		return -ENOMEM;

	backlight->wdev = wdev;
	mutex_init(&backlight->lock);
	INIT_WORK(&backlight->hotkey_work, np940x3m_hotkey_work);
	dev_set_drvdata(&wdev->dev, backlight);

	err = np940x3m_enable_backlight(backlight);
	if (err)
		return err;

	err = np940x3m_read_brightness(backlight, &brightness);
	if (err)
		return err;

	backlight->led.name = "samsung::kbd_backlight";
	backlight->led.max_brightness = KBD_BACKLIGHT_MAX_BRIGHTNESS;
	backlight->led.brightness = brightness;
	backlight->led.brightness_set_blocking = np940x3m_led_set_blocking;
	backlight->led.flags = LED_BRIGHT_HW_CHANGED;

	err = devm_led_classdev_register(&wdev->dev, &backlight->led);
	if (err)
		return err;

	WRITE_ONCE(active_backlight, backlight);
	err = i8042_install_filter(np940x3m_i8042_filter);
	if (err) {
		WRITE_ONCE(active_backlight, NULL);
		dev_err(&wdev->dev, "failed to install Fn-key filter: %d\n", err);
		return err;
	}

	backlight->filter_installed = true;
	dev_info(&wdev->dev,
		 "keyboard backlight ready at brightness %u/%u\n",
		 brightness, KBD_BACKLIGHT_MAX_BRIGHTNESS);
	return 0;
}

static void np940x3m_remove(struct wmi_device *wdev)
{
	struct np940x3m_backlight *backlight = dev_get_drvdata(&wdev->dev);

	if (!backlight)
		return;

	WRITE_ONCE(active_backlight, NULL);
	if (backlight->filter_installed)
		i8042_remove_filter(np940x3m_i8042_filter);
	cancel_work_sync(&backlight->hotkey_work);
}

static const struct wmi_device_id np940x3m_wmi_ids[] = {
	{ .guid_string = WM00_GUID },
	{}
};
MODULE_DEVICE_TABLE(wmi, np940x3m_wmi_ids);

static struct wmi_driver np940x3m_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.pm = &np940x3m_pm_ops,
	},
	.id_table = np940x3m_wmi_ids,
	.probe = np940x3m_probe,
	.remove = np940x3m_remove,
};

module_wmi_driver(np940x3m_driver);

MODULE_DESCRIPTION("Samsung NP940X3M keyboard backlight driver");
MODULE_LICENSE("GPL");
