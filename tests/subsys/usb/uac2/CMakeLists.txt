# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(uac2)

zephyr_library_include_directories(
  ${ZEPHYR_BASE}/subsys/usb/device_next
  ${ZEPHYR_BASE}/subsys/usb/device_next/class
)

if(CONFIG_USBD_AUDIO2_CLASS)
  target_sources(app PRIVATE src/uac2_ctrl.c)
else()
  target_sources(app PRIVATE src/uac2_desc.c)
endif()
