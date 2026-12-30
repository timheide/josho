/*
 * MTP settings for TinyUSB.
 *
 * esp_tinyusb's tusb_config.h knows nothing about MTP, so this header is
 * force-included (see CMakeLists.txt) into the TinyUSB library and into
 * usb_mtp.c. It must only contain plain #defines: it is read before
 * tusb_option.h and mtp.h, and the MTP_* names below are only expanded later
 * inside mtp_device.c.
 */
#pragma once

#define CFG_TUD_MTP                     1

/* One bulk transfer. Bigger than the 64 byte packet so that each callback
 * moves a useful amount of file data. Must be a multiple of 64. */
#define CFG_TUD_MTP_EP_BUFSIZE          4096
#define CFG_TUD_MTP_EP_CONTROL_BUFSIZE  16

/* libmtp only treats the device as MTP (not plain PTP) when it sees this. */
#define CFG_TUD_MTP_DEVICEINFO_EXTENSIONS "microsoft.com: 1.0; "

/* FormatStore is deliberately missing: the host must not format the card. */
#define CFG_TUD_MTP_DEVICEINFO_SUPPORTED_OPERATIONS \
    MTP_OP_GET_DEVICE_INFO,                         \
    MTP_OP_OPEN_SESSION,                            \
    MTP_OP_CLOSE_SESSION,                           \
    MTP_OP_GET_STORAGE_IDS,                         \
    MTP_OP_GET_STORAGE_INFO,                        \
    MTP_OP_GET_NUM_OBJECTS,                         \
    MTP_OP_GET_OBJECT_HANDLES,                      \
    MTP_OP_GET_OBJECT_INFO,                         \
    MTP_OP_GET_OBJECT,                              \
    MTP_OP_GET_PARTIAL_OBJECT,                      \
    MTP_OP_DELETE_OBJECT,                           \
    MTP_OP_SEND_OBJECT_INFO,                        \
    MTP_OP_SEND_OBJECT,                             \
    MTP_OP_GET_DEVICE_PROP_DESC,                    \
    MTP_OP_GET_DEVICE_PROP_VALUE

#define CFG_TUD_MTP_DEVICEINFO_SUPPORTED_EVENTS \
    MTP_EVENT_OBJECT_ADDED,                     \
    MTP_EVENT_OBJECT_REMOVED

#define CFG_TUD_MTP_DEVICEINFO_SUPPORTED_DEVICE_PROPERTIES \
    MTP_DEV_PROP_DEVICE_FRIENDLY_NAME

#define CFG_TUD_MTP_DEVICEINFO_CAPTURE_FORMATS \
    MTP_OBJ_FORMAT_UNDEFINED,                  \
    MTP_OBJ_FORMAT_ASSOCIATION

#define CFG_TUD_MTP_DEVICEINFO_PLAYBACK_FORMATS \
    MTP_OBJ_FORMAT_UNDEFINED,                   \
    MTP_OBJ_FORMAT_ASSOCIATION,                 \
    MTP_OBJ_FORMAT_TEXT,                        \
    MTP_OBJ_FORMAT_HTML,                        \
    MTP_OBJ_FORMAT_WAV,                         \
    MTP_OBJ_FORMAT_MP3,                         \
    MTP_OBJ_FORMAT_AVI,                         \
    MTP_OBJ_FORMAT_MPEG,                        \
    MTP_OBJ_FORMAT_EXIF_JPEG,                   \
    MTP_OBJ_FORMAT_BMP,                         \
    MTP_OBJ_FORMAT_GIF,                         \
    MTP_OBJ_FORMAT_PNG,                         \
    MTP_OBJ_FORMAT_TIFF,                        \
    MTP_OBJ_FORMAT_MP4
