/*
 * Copyright 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/usb/class/usbd_uac2.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/ztest.h>

#include <usbd_class_api.h>

#define SET_CLASS_REQUEST_TYPE 0x21U
#define GET_CLASS_REQUEST_TYPE 0xA1U

#define UAC2_REQ_CUR   0x01U
#define UAC2_REQ_RANGE 0x02U

#define CS_CLOCK_VALID_CONTROL 0x02U

#define ACLK_VALID_ID    UAC2_ENTITY_ID(DT_NODELABEL(aclk_valid))
#define ACLK_NO_VALID_ID UAC2_ENTITY_ID(DT_NODELABEL(aclk_no_valid))

USBD_DEVICE_DEFINE(uac2_ctrl_usbd, DEVICE_DT_GET(DT_NODELABEL(uac2_ctrl_udc)), 0x2fe3, 0xffff);

NET_BUF_POOL_FIXED_DEFINE(uac2_ctrl_test_pool, 2, 16, 0, NULL);

static struct net_buf *test_buf;

static struct usbd_class_data *find_uac2_class_data(const struct device *dev)
{
	STRUCT_SECTION_FOREACH_ALTERNATE(usbd_class_fs, usbd_class_node, c_nd) {
		if (usbd_class_get_private(c_nd->c_data) == dev) {
			c_nd->c_data->uds_ctx = &uac2_ctrl_usbd;
			return c_nd->c_data;
		}
	}

	return NULL;
}

static void uac2_ctrl_before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_buf = net_buf_alloc(&uac2_ctrl_test_pool, K_NO_WAIT);
	zassert_not_null(test_buf);
}

static void uac2_ctrl_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (test_buf != NULL) {
		net_buf_unref(test_buf);
		test_buf = NULL;
	}
}

ZTEST(uac2_ctrl, test_clock_valid_get_cur)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(uac2_ctrl_test));
	struct usbd_class_data *c_data = find_uac2_class_data(dev);
	struct usb_setup_packet setup = {
		.bmRequestType = GET_CLASS_REQUEST_TYPE,
		.bRequest = UAC2_REQ_CUR,
		.wValue = CS_CLOCK_VALID_CONTROL << 8,
		.wIndex = ACLK_VALID_ID << 8,
		.wLength = 1U,
	};
	struct net_buf *buf;

	zassert_not_null(c_data, "UAC2 class data not found");

	/* Standard 1-byte Layout 1 GET_CUR returns bCUR = 1 (valid) */
	buf = usbd_class_control_to_host(c_data, &setup);
	zassert_not_null(buf);
	zassert_equal(buf->len, 1U);
	zassert_equal(buf->data[0], 1U);
	net_buf_unref(buf);

	/* Larger wLength is clamped to the 1-byte Layout 1 parameter block */
	setup.wLength = 4U;
	buf = usbd_class_control_to_host(c_data, &setup);
	zassert_not_null(buf);
	zassert_equal(buf->len, 1U);
	zassert_equal(buf->data[0], 1U);
	net_buf_unref(buf);

	/* Zero wLength returns a 0-length data IN buffer */
	setup.wLength = 0U;
	buf = usbd_class_control_to_host(c_data, &setup);
	zassert_not_null(buf);
	zassert_equal(buf->len, 0U);
	net_buf_unref(buf);
}

ZTEST(uac2_ctrl, test_clock_valid_not_present)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(uac2_ctrl_test));
	struct usbd_class_data *c_data = find_uac2_class_data(dev);
	struct usb_setup_packet setup = {
		.bmRequestType = GET_CLASS_REQUEST_TYPE,
		.bRequest = UAC2_REQ_CUR,
		.wValue = CS_CLOCK_VALID_CONTROL << 8,
		.wIndex = ACLK_NO_VALID_ID << 8,
		.wLength = 1U,
	};
	struct net_buf *buf;

	zassert_not_null(c_data, "UAC2 class data not found");

	/* Clock Source without validity-control must stall (NULL) */
	buf = usbd_class_control_to_host(c_data, &setup);
	zassert_is_null(buf);
}

ZTEST(uac2_ctrl, test_clock_valid_rejects_invalid_requests)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(uac2_ctrl_test));
	struct usbd_class_data *c_data = find_uac2_class_data(dev);
	struct usb_setup_packet setup = {
		.bmRequestType = GET_CLASS_REQUEST_TYPE,
		.bRequest = UAC2_REQ_RANGE,
		.wValue = CS_CLOCK_VALID_CONTROL << 8,
		.wIndex = ACLK_VALID_ID << 8,
		.wLength = 4U,
	};
	struct net_buf *buf;
	int ret;

	zassert_not_null(c_data, "UAC2 class data not found");

	/* UAC2 5.2.5.1.2: Only CUR attribute is supported; RANGE must stall */
	buf = usbd_class_control_to_host(c_data, &setup);
	zassert_is_null(buf);

	/* Clock Validity Control is read-only; SET_CUR must stall */
	setup.bmRequestType = SET_CLASS_REQUEST_TYPE;
	setup.bRequest = UAC2_REQ_CUR;
	setup.wLength = 1U;
	ret = usbd_class_control_to_dev(c_data, &setup, NULL);
	zassert_equal(ret, -ENOTSUP);

	net_buf_add_u8(test_buf, 1U);
	ret = usbd_class_control_to_dev(c_data, &setup, test_buf);
	zassert_equal(ret, -ENOTSUP);

	/* Non-zero channel number must stall */
	setup.bmRequestType = GET_CLASS_REQUEST_TYPE;
	setup.bRequest = UAC2_REQ_CUR;
	setup.wValue = (CS_CLOCK_VALID_CONTROL << 8) | 0x01U;
	buf = usbd_class_control_to_host(c_data, &setup);
	zassert_is_null(buf);
}

ZTEST_SUITE(uac2_ctrl, NULL, NULL, uac2_ctrl_before, uac2_ctrl_after, NULL);
