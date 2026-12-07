/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/class/usbd_uvc.h>
#include <zephyr/ztest.h>

#include <sample_usbd.h>
#include <usbh_ch9.h>
#include <usbh_device.h>
#include <uvc.h>

#include "../../../../../drivers/video/video_common.h"

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

const struct video_format test_formats[] = {
	/* Format 1 (YUYV): 3 frames */
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 640, .height = 480},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 320, .height = 240},
	{.pixelformat = VIDEO_PIX_FMT_YUYV, .width = 160, .height = 120},
	/* Format 2 (RGB565): 1 frame */
	{.pixelformat = VIDEO_PIX_FMT_RGB565, .width = 320, .height = 240},
};

const struct device *const uvc_dev = DEVICE_DT_GET(DT_NODELABEL(uvc_device));
const struct device *const video_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));

static struct usbd_context *test_usbd;

USBH_CONTROLLER_DEFINE(test_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

struct usbh_context *const uhs_ctx = &test_uhs_ctx;

#define UVC_TEST_VS_IFNUM 1

static int uvc_test_vs_get(struct usb_device *const udev, const uint8_t request,
			   const uint8_t selector, void *const data, const uint16_t len)
{
	const uint8_t bmRequestType = (USB_REQTYPE_DIR_TO_HOST << 7) |
				      (USB_REQTYPE_TYPE_CLASS << 5) |
				      (USB_REQTYPE_RECIPIENT_INTERFACE << 0);
	struct net_buf *buf;
	int ret;

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf, "Failed to allocate USB transfer buffer");

	ret = usbh_req_setup(udev, bmRequestType, request, selector << 8, UVC_TEST_VS_IFNUM, len,
			     buf);
	if (ret != 0) {
		goto out;
	}

	if (buf->len != len) {
		ret = -EMSGSIZE;
		goto out;
	}

	memcpy(data, buf->data, len);

out:
	usbh_xfer_buf_free(udev, buf);
	return ret;
}

static int uvc_test_vs_set(struct usb_device *const udev, const uint8_t selector,
			   const void *const data, const uint16_t len)
{
	const uint8_t bmRequestType = (USB_REQTYPE_DIR_TO_DEVICE << 7) |
				      (USB_REQTYPE_TYPE_CLASS << 5) |
				      (USB_REQTYPE_RECIPIENT_INTERFACE << 0);
	struct net_buf *buf;
	int ret;

	buf = usbh_xfer_buf_alloc(udev, len);
	zassert_not_null(buf, "Failed to allocate USB transfer buffer");

	net_buf_add_mem(buf, data, len);

	ret = usbh_req_setup(udev, bmRequestType, UVC_SET_CUR, selector << 8, UVC_TEST_VS_IFNUM,
			     len, buf);

	usbh_xfer_buf_free(udev, buf);
	return ret;
}

ZTEST(uvc_test, test_virtual_device_virtual_host)
{
	const struct device *uvc_dev;

	uvc_dev = device_get_binding("usbh_uvc_0");
	zassert_not_null(uvc_dev, "No USB host UVC instance available");
	LOG_INF("%s", uvc_dev->name);

	/* TODO: test the video devices here. */
}

ZTEST(uvc_test, test_vs_probe_commit)
{
	struct usb_device *udev;
	struct uvc_probe req = {0};
	struct uvc_probe resp = {0};
	struct video_format fmt = {0};
	uint8_t info = 0;
	uint16_t len_le = 0;
	int ret;

	udev = usbh_device_get_any(uhs_ctx);
	zassert_not_null(udev, "No USB device connected to host");

	/* Format 1 has 3 frames, total 2 formats */
	req.bFormatIndex = 1;
	req.bFrameIndex = 1;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_ok(ret, "SET_CUR PROBE (fmt=1, frm=1) failed: %d", ret);

	ret = uvc_test_vs_get(udev, UVC_GET_MAX, UVC_VS_PROBE_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret, "GET_MAX PROBE on fmt=1 failed: %d", ret);
	zassert_equal(resp.bFormatIndex, 2, "Expected 2 formats, got %u", resp.bFormatIndex);
	zassert_equal(resp.bFrameIndex, 3, "Expected 3 frames for fmt=1, got %u", resp.bFrameIndex);

	/* Switch probe to Format 2 (1 frame) and verify max frame count updates */
	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 2;
	req.bFrameIndex = 1;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_ok(ret, "SET_CUR PROBE (fmt=2, frm=1) failed: %d", ret);

	ret = uvc_test_vs_get(udev, UVC_GET_MAX, UVC_VS_PROBE_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret, "GET_MAX PROBE on fmt=2 failed: %d", ret);
	zassert_equal(resp.bFormatIndex, 2);
	zassert_equal(resp.bFrameIndex, 1, "Expected 1 frame for fmt=2, got %u", resp.bFrameIndex);

	/*
	 * Switch from 1-frame Format 2 directly to Format 1, Frame 3:
	 * bFrameIndex must be validated against the newly requested Format 1 (3 frames),
	 * not the previously active Format 2 (1 frame).
	 */
	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 1;
	req.bFrameIndex = 3;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_ok(ret, "SET_CUR PROBE switching to fmt=1, frm=3 failed: %d", ret);

	ret = uvc_test_vs_get(udev, UVC_GET_CUR, UVC_VS_PROBE_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret, "GET_CUR PROBE after switch failed: %d", ret);
	zassert_equal(resp.bFormatIndex, 1);
	zassert_equal(resp.bFrameIndex, 3);

	/*
	 * Switch back to Format 2 with bFrameIndex == 0:
	 * frame_id must reset to 1 rather than keeping 3 (out of range for Format 2).
	 */
	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 2;
	req.bFrameIndex = 0;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_ok(ret, "SET_CUR PROBE (fmt=2, frm=0) failed: %d", ret);

	ret = uvc_test_vs_get(udev, UVC_GET_CUR, UVC_VS_PROBE_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret);
	zassert_equal(resp.bFormatIndex, 2);
	zassert_equal(resp.bFrameIndex, 1);

	/* Out-of-range format/frame indices must stall (-EPIPE) */
	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 3;
	req.bFrameIndex = 1;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_equal(ret, -EPIPE, "Expected stall for out-of-range bFormatIndex");

	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 2;
	req.bFrameIndex = 2;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_equal(ret, -EPIPE, "Expected stall for out-of-range bFrameIndex");

	/* Commit Format 1, Frame 2 (YUYV 320x240) */
	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 1;
	req.bFrameIndex = 2;
	ret = uvc_test_vs_set(udev, UVC_VS_COMMIT_CONTROL, &req, sizeof(req));
	zassert_ok(ret, "SET_CUR COMMIT (fmt=1, frm=2) failed: %d", ret);

	ret = uvc_test_vs_get(udev, UVC_GET_CUR, UVC_VS_COMMIT_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret);
	zassert_equal(resp.bFormatIndex, 1);
	zassert_equal(resp.bFrameIndex, 2);

	ret = video_get_format(uvc_dev, &fmt);
	zassert_ok(ret);
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_YUYV);
	zassert_equal(fmt.width, 320);
	zassert_equal(fmt.height, 240);

	/* Probe Format 2, Frame 1 and confirm active COMMIT state is isolated */
	memset(&req, 0, sizeof(req));
	req.bFormatIndex = 2;
	req.bFrameIndex = 1;
	ret = uvc_test_vs_set(udev, UVC_VS_PROBE_CONTROL, &req, sizeof(req));
	zassert_ok(ret);

	ret = uvc_test_vs_get(udev, UVC_GET_CUR, UVC_VS_PROBE_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret);
	zassert_equal(resp.bFormatIndex, 2);
	zassert_equal(resp.bFrameIndex, 1);

	ret = uvc_test_vs_get(udev, UVC_GET_CUR, UVC_VS_COMMIT_CONTROL, &resp, sizeof(resp));
	zassert_ok(ret);
	zassert_equal(resp.bFormatIndex, 1, "PROBE mutated COMMIT bFormatIndex");
	zassert_equal(resp.bFrameIndex, 2, "PROBE mutated COMMIT bFrameIndex");

	ret = video_get_format(uvc_dev, &fmt);
	zassert_ok(ret);
	zassert_equal(fmt.pixelformat, VIDEO_PIX_FMT_YUYV);
	zassert_equal(fmt.width, 320);
	zassert_equal(fmt.height, 240);

	/* GET_INFO and GET_LEN must succeed on VS_COMMIT_CONTROL */
	ret = uvc_test_vs_get(udev, UVC_GET_INFO, UVC_VS_COMMIT_CONTROL, &info, sizeof(info));
	zassert_ok(ret, "GET_INFO on VS_COMMIT_CONTROL failed: %d", ret);
	zassert_equal(info, UVC_INFO_SUPPORTS_GET | UVC_INFO_SUPPORTS_SET);

	ret = uvc_test_vs_get(udev, UVC_GET_LEN, UVC_VS_COMMIT_CONTROL, &len_le, sizeof(len_le));
	zassert_ok(ret, "GET_LEN on VS_COMMIT_CONTROL failed: %d", ret);
	zassert_equal(sys_le16_to_cpu(len_le), sizeof(struct uvc_probe));

	/* Unsupported GET_MAX on VS_COMMIT_CONTROL must stall */
	ret = uvc_test_vs_get(udev, UVC_GET_MAX, UVC_VS_COMMIT_CONTROL, &resp, sizeof(resp));
	zassert_equal(ret, -EPIPE, "Expected stall for GET_MAX on VS_COMMIT_CONTROL");
}

void *uvc_test_enable(void)
{
	int ret;

	uvc_device_init(uvc_dev, video_dev);

	for (size_t i = 0; i < ARRAY_SIZE(test_formats); i++) {
		struct video_format fmt = test_formats[i];

		ret = video_estimate_fmt_size(&fmt);
		zassert_ok(ret);

		ret = uvc_device_add_format(uvc_dev, &fmt);
		zassert_ok(ret);
	}

	ret = uvc_device_enable(uvc_dev);
	zassert_ok(ret, "Failed to initialize UVC device class");

	ret = usbh_init(uhs_ctx);
	zassert_ok(ret, "Failed to initialize USB host");

	ret = usbh_enable(uhs_ctx);
	zassert_ok(ret, "Failed to enable USB host");

	ret = uhc_bus_reset(uhs_ctx->dev);
	zassert_ok(ret, "Failed to signal bus reset");

	ret = uhc_bus_resume(uhs_ctx->dev);
	zassert_ok(ret, "Failed to signal bus resume");

	ret = uhc_sof_enable(uhs_ctx->dev);
	zassert_ok(ret, "Failed to enable SoF generator");

	LOG_INF("Host controller enabled");

	test_usbd = sample_usbd_setup_device(NULL);
	zassert_not_null(test_usbd, "Failed to setup USB device");

	ret = usbd_init(test_usbd);
	zassert_ok(ret, "Failed to initialize device support");

	ret = usbd_enable(test_usbd);
	zassert_ok(ret, "Failed to enable device support");

	LOG_INF("Device support enabled");

	/* Allow the host time to reset the device. */
	k_msleep(200);

	return NULL;
}

void uvc_test_shutdown(void *f)
{
	int ret;

	ret = usbd_disable(test_usbd);
	zassert_ok(ret, "Failed to disable device support");

	ret = usbd_shutdown(test_usbd);
	zassert_ok(ret, "Failed to shutdown device support");

	ret = uvc_device_shutdown(uvc_dev);
	zassert_ok(ret, "Failed to shutdown UVC device class");

	LOG_INF("Device support disabled");

	ret = usbh_disable(uhs_ctx);
	zassert_ok(ret, "Failed to disable USB host");

	ret = usbh_shutdown(uhs_ctx);
	zassert_ok(ret, "Failed to shutdown host support");

	LOG_INF("Host controller disabled");
}

ZTEST_SUITE(uvc_test, NULL, uvc_test_enable, NULL, NULL, uvc_test_shutdown);
