// SPDX-License-Identifier: GPL-2.0
/* itel S666LN legacy ISP6S sensors. I2C addresses use MTK's 8-bit notation. */
#include <linux/delay.h>
#include <linux/kernel.h>
#include "kd_camera_typedef.h"
#include "kd_imgsensor.h"
#include "kd_imgsensor_define.h"
#include "kd_imgsensor_errcode.h"
#include "imgsensor_sensor_list.h"

extern int iReadRegI2CTiming(u8 *, u16, u8 *, u16, u16, u16);
extern int iBurstWriteReg_multi(u8 *, u32, u16, u16, u16);

struct rs4_mode {
	u32 pclk, line, frame, rate, fps;
	struct SENSOR_WINSIZE_INFO_STRUCT crop;
	const u8 *data;
	unsigned int size;
};

#include "rs4_settings.h"

/* The legacy core serializes callbacks and selects the bus per sensor. */
struct rs4_sensor {
	u16 id, id_reg, addr, width;
	const u8 *init;
	unsigned int init_size;
	const struct rs4_mode *modes;
	unsigned int count;
	const struct rs4_mode *mode;
	u32 min_frame, frame, shutter;
	bool opened;
};

#define SENSOR_DATA(name, chip, reg, bus, bytes) { \
	chip, reg, bus, bytes, name##_init, sizeof(name##_init), \
	name##_modes, ARRAY_SIZE(name##_modes), name##_modes, \
}

static struct rs4_sensor hi = SENSOR_DATA(hi5022q, HI5022Q_SENSOR_ID, 0x0716, 0x44, 4);
static struct rs4_sensor jn = SENSOR_DATA(s5kjn1, S5KJN1_SENSOR_ID, 0x0000, 0x20, 4);
static struct rs4_sensor gc = SENSOR_DATA(gc08a8, GC08A8_SENSOR_ID, 0x03f0, 0x62, 3);

static bool rs4_detect_at(struct rs4_sensor *s, u16 addr)
{
	int retry, i;
	u16 id = 0;

	for (retry = 0; retry < 2; retry++) {
		id = 0;
		for (i = 0; i < 2; i++) {
			u16 reg = s->id_reg + i;
			u8 cmd[] = { reg >> 8, reg }, value;

			if (iReadRegI2CTiming(cmd, 2, &value, 1, addr, 400))
				break;
			id = (id << 8) | value;
		}
		if (i == 2 && id == s->id) {
			s->addr = addr;
			pr_info("RS4 camera: detected %04x at %02x\n", id, addr);
			return true;
		}
	}
	pr_info("RS4 camera: expected %04x at %02x, read %04x (%d bytes)\n",
		s->id, addr, id, i);
	return false;
}

static bool rs4_detect(struct rs4_sensor *s)
{
	/* GC08A8 ID reads in the S666LN 5.10 driver, in probe order. */
	static const u16 gc_addrs[] = { 0x62, 0x20, 0x22, 0x24 };
	unsigned int i;

	if (s != &gc)
		return rs4_detect_at(s, s->addr);
	for (i = 0; i < ARRAY_SIZE(gc_addrs); i++)
		if (rs4_detect_at(s, gc_addrs[i]))
			return true;
	return false;
}

static int rs4_table(struct rs4_sensor *s, const u8 *data, unsigned int size)
{
	u8 buf[256];
	unsigned int chunk;

	if (size % s->width)
		return -EINVAL;
	while (size) {
		chunk = min(size, 64U * s->width);
		memcpy(buf, data, chunk);
		if (iBurstWriteReg_multi(buf, chunk, s->addr, s->width, 400)) {
			pr_err("RS4 camera %04x: burst failed at %02x%02x, remaining %u\n",
			       s->id, buf[0], buf[1], size);
			return -EIO;
		}
		size -= chunk;
		data += chunk;
	}
	return 0;
}

static int rs4_write(struct rs4_sensor *s, u16 reg, u16 value, bool byte)
{
	u8 buf[] = { reg >> 8, reg, byte ? value : value >> 8, value };
	u16 len = byte ? 3 : 4;

	if (!s->opened)
		return -ENODEV;
	return iBurstWriteReg_multi(buf, len, s->addr, len, 400);
}

/*
 * HI5022Q modules carry per-unit crosstalk (XGC) and Quad Bayer (QBGC) gain
 * grids in the EEPROM: a valid flag, XGC, QBGC, OPC and an 8-bit checksum.
 * The sensor needs XGC and QBGC in its SRAM after every power up.
 */
#define HI_EEPROM_ADDR	0xa0
#define HI_CAL_BASE	0x0cd5
#define HI_XGC_SIZE	0x780
#define HI_QBGC_SIZE	0x500
#define HI_OPC_SIZE	0x800
#define HI_CAL_SIZE	(1 + HI_XGC_SIZE + HI_QBGC_SIZE + HI_OPC_SIZE + 1)

static u8 hi_cal[HI_CAL_SIZE];
static bool hi_cal_valid;

static bool hi_read_cal(void)
{
	unsigned int i, len;
	u8 sum = 0;

	if (hi_cal_valid)
		return true;
	for (i = 0; i < HI_CAL_SIZE; i += len) {
		u16 reg = HI_CAL_BASE + i;
		u8 cmd[] = { reg >> 8, reg };

		len = min(HI_CAL_SIZE - i, 255U);
		if (iReadRegI2CTiming(cmd, 2, hi_cal + i, len, HI_EEPROM_ADDR, 400)) {
			pr_err("RS4 camera 5022: calibration read failed at %04x\n", reg);
			return false;
		}
	}
	for (i = 1; i < HI_CAL_SIZE - 1; i++)
		sum += hi_cal[i];
	hi_cal_valid = hi_cal[0] == 1 && sum == hi_cal[HI_CAL_SIZE - 1];
	pr_info("RS4 camera 5022: calibration flag %u, sum %02x/%02x\n",
		hi_cal[0], sum, hi_cal[HI_CAL_SIZE - 1]);
	return hi_cal_valid;
}

/* The EEPROM words are little endian, the sensor takes them big endian. */
static int hi_write_grid(struct rs4_sensor *s, u16 page, const u8 *data,
			 unsigned int size)
{
	unsigned int off, len, i;
	u8 buf[254];

	if (rs4_write(s, 0xffff, page, false))
		return -EIO;
	for (off = 0; off < size; off += len) {
		len = min(size - off, 252U);
		buf[0] = off >> 8;
		buf[1] = off;
		for (i = 0; i < len; i += 2) {
			buf[2 + i] = data[off + i + 1];
			buf[3 + i] = data[off + i];
		}
		if (iBurstWriteReg_multi(buf, len + 2, s->addr, len + 2, 400)) {
			rs4_write(s, 0xffff, 0, false);
			return -EIO;
		}
	}
	return rs4_write(s, 0xffff, 0, false);
}

static int hi_clear_bit(struct rs4_sensor *s, u16 reg, u8 bit)
{
	u8 cmd[] = { reg >> 8, reg }, value[2];

	if (iReadRegI2CTiming(cmd, 2, &value[0], 1, s->addr, 400))
		return -EIO;
	cmd[1]++;
	if (iReadRegI2CTiming(cmd, 2, &value[1], 1, s->addr, 400))
		return -EIO;
	return rs4_write(s, reg, (value[0] << 8 | value[1]) & ~BIT(bit), false);
}

/* Same order as the stock driver. The camera still works without it. */
static void hi_apply_cal(struct rs4_sensor *s)
{
	const u8 *xgc = hi_cal + 1, *qbgc = xgc + HI_XGC_SIZE;
	int ret;

	if (!hi_read_cal())
		return;
	ret = hi_clear_bit(s, 0x0318, 4) ||
	      hi_write_grid(s, 0x0a40, xgc, HI_XGC_SIZE / 2) ||
	      hi_write_grid(s, 0x0b40, xgc + HI_XGC_SIZE / 2, HI_XGC_SIZE / 2) ||
	      rs4_write(s, 0x0b32, 0xaaaa, false) ||
	      hi_clear_bit(s, 0x0318, 3) ||
	      hi_write_grid(s, 0x0e40, qbgc, HI_QBGC_SIZE) ||
	      rs4_write(s, 0x0b32, 0xaaaa, false);
	pr_info("RS4 camera 5022: calibration %s\n", ret ? "failed" : "applied");
}

static u32 rs4_open(struct rs4_sensor *s)
{
	unsigned int offset = 0;

	s->opened = false;
	if (!rs4_detect(s))
		return ERROR_SENSOR_CONNECT_FAIL;
	if (s == &jn) {
		/* Reset, then allow the internal firmware to start. */
		if (rs4_table(s, s->init, 24))
			return ERROR_SENSOR_CONNECT_FAIL;
		msleep(6);
		if (rs4_table(s, s->init + 24, 4))
			return ERROR_SENSOR_CONNECT_FAIL;
		msleep(10);
		offset = 28;
	}
	if (rs4_table(s, s->init + offset, s->init_size - offset))
		return ERROR_SENSOR_CONNECT_FAIL;
	s->mode = s->modes;
	s->min_frame = s->frame = s->mode->frame;
	s->shutter = 0;
	s->opened = true;
	if (s == &hi)
		hi_apply_cal(s);
	return ERROR_NONE;
}

static int rs4_stream(struct rs4_sensor *s, bool on)
{
	int ret = s == &hi ? rs4_write(s, 0x0b00, on << 8, false) :
			     rs4_write(s, 0x0100, on, true);

	if (!ret)
		msleep(10);
	pr_info("RS4 camera %04x: stream=%d ret=%d\n", s->id, on, ret);
	return ret;
}

static u32 rs4_close(struct rs4_sensor *s)
{
	int ret = s->opened && rs4_stream(s, false);

	s->opened = false;
	return ret ? ERROR_SENSOR_CONNECT_FAIL : ERROR_NONE;
}

static u32 rs4_control(struct rs4_sensor *s, unsigned int index)
{
	const struct rs4_mode *m;

	if (index >= s->count)
		return ERROR_INVALID_SCENARIO_ID;
	m = &s->modes[index];
	if (!s->opened || rs4_table(s, m->data, m->size) ||
	    (s == &jn && rs4_write(s, 0x0101, 0, true)))
		return ERROR_SENSOR_CONNECT_FAIL;
	s->mode = m;
	pr_info("RS4 camera %04x: scenario %u, %ux%u\n", s->id, index,
		m->crop.w2_tg_size, m->crop.h2_tg_size);
	s->min_frame = s->frame = m->frame;
	s->shutter = 0;
	return ERROR_NONE;
}

static u32 rs4_info(struct rs4_sensor *s, MSDK_SENSOR_INFO_STRUCT *info)
{
	*info = (MSDK_SENSOR_INFO_STRUCT) {
		.SensorClockFreq = 24,
		.SensorClockPolarity = 1, .SensorClockFallingPolarity = 1,
		.SensorClockFallingCount = 2, .SensorClockDividCount = 3,
		.SensorPixelClockCount = 3, .SensorDataLatchCount = 2,
		.SensorHsyncPolarity = 1, .SensorVsyncPolarity = 1,
		.SensorInterruptDelayLines = 4, .SensorResetDelayCount = 5,
		.SensroInterfaceType = SENSOR_INTERFACE_TYPE_MIPI,
		.SensorOutputDataFormat = s == &gc ? SENSOR_OUTPUT_FORMAT_RAW_B :
			SENSOR_OUTPUT_FORMAT_RAW_4CELL_Gr,
		.SensorMIPILaneNumber = SENSOR_MIPI_4_LANE,
		.CaptureDelayFrame = 2, .PreviewDelayFrame = s == &jn ? 1 : 2,
		.VideoDelayFrame = 2, .HighSpeedVideoDelayFrame = s == &hi ? 3 : 2,
		.SlimVideoDelayFrame = s == &hi ? 3 : 2,
		.Custom1DelayFrame = 2, .Custom2DelayFrame = 2,
		.Custom3DelayFrame = 2, .Custom4DelayFrame = 2,
		.SensorDrivingCurrent = s == &hi ? 3 : s == &jn ? 2 : 1,
		.AEISPGainDelayFrame = 2, .FrameTimeDelayFrame = s == &hi ? 1 : 2,
		.MIPIDataLowPwr2HighSpeedSettleDelayCount = 85,
		.SensorPacketECCOrder = 1, .SensorModeNum = s->count,
		.PDAF_Support = s == &gc ? 0 : 2,
	};
	return ERROR_NONE;
}

static u32 rs4_resolution(struct rs4_sensor *s, MSDK_SENSOR_RESOLUTION_INFO_STRUCT *r)
{
	memset(r, 0, sizeof(*r));
#define RES(name, n) do { \
	r->Sensor##name##Width = s->modes[n].crop.w2_tg_size; \
	r->Sensor##name##Height = s->modes[n].crop.h2_tg_size; \
} while (0)
	RES(Preview, 0);
	RES(Full, 1);
	RES(Video, 2);
	RES(HighSpeedVideo, 3);
	RES(SlimVideo, 4);
	if (s->count == 9) {
		RES(Custom1, 5);
		RES(Custom2, 6);
		RES(Custom3, 7);
		RES(Custom4, 8);
	}
#undef RES
	return ERROR_NONE;
}

static int rs4_set_frame(struct rs4_sensor *s, u32 frame)
{
	u32 margin = s == &jn ? 4 : 16;

	frame = clamp_t(u32, frame, s->shutter + margin, 65535);
	if (rs4_write(s, s == &hi ? 0x050c : 0x0340, frame, false))
		return -EIO;
	s->frame = frame;
	return 0;
}

static int rs4_expose(struct rs4_sensor *s, u64 lines, u32 frame)
{
	s->shutter = clamp_t(u64, lines, s == &hi ? 16 : 4, 65519);
	if (rs4_set_frame(s, frame > 1 ? frame : s->min_frame))
		return -EIO;
	if (s == &hi)
		return rs4_write(s, 0x0512, 0, false) ||
		       rs4_write(s, 0x0510, s->shutter, false);
	if (rs4_write(s, 0x0202, s->shutter, false))
		return -EIO;
	return s == &jn && (rs4_write(s, 0x0702, 0, false) ||
			    rs4_write(s, 0x0704, 0, false));
}

/* Legacy CSI-2 RAW10 and phase data descriptors from the RS4 sensor HAL ABI. */
static const struct SENSOR_VC_INFO_STRUCT hi_vc = {
	.VC_Num = 2, .VC_PixelNum = 10,
	.VC0_DataType = 0x2b, .VC0_SIZEH = 4096, .VC0_SIZEV = 3072,
	.VC2_DataType = 0x30, .VC2_SIZEH = 1280, .VC2_SIZEV = 1536,
};

static const struct SENSOR_VC_INFO_STRUCT jn_vc = {
	.VC_Num = 3, .VC_PixelNum = 10, .EXPO_Ratio = 8, .ODValue = 64,
	.VC0_DataType = 0x2b, .VC0_SIZEH = 4080, .VC0_SIZEV = 3072,
	.VC1_SIZEH = 640, .VC1_SIZEV = 1,
	.VC2_ID = 1, .VC2_DataType = 0x30, .VC2_SIZEH = 636, .VC2_SIZEV = 3056,
	.VC3_ID = 3,
};

static const struct SET_PD_BLOCK_INFO_T hi_pd = {
	.i4PitchX = 8, .i4PitchY = 8, .i4PairNum = 4, .i4SubBlkW = 8, .i4SubBlkH = 2,
	.i4PosL = { {1, 0}, {3, 3}, {7, 4}, {5, 7} },
	.i4PosR = { {0, 0}, {2, 3}, {6, 4}, {4, 7} },
	.iMirrorFlip = 3, .i4BlockNumX = 512, .i4BlockNumY = 384,
};

static const struct SET_PD_BLOCK_INFO_T jn_pd = {
	.i4PitchX = 8, .i4PitchY = 8, .i4PairNum = 4, .i4SubBlkW = 8, .i4SubBlkH = 2,
	.i4PosL = { {0, 0}, {2, 3}, {4, 7}, {6, 4} },
	.i4PosR = { {1, 0}, {3, 3}, {5, 7}, {7, 4} },
	.i4BlockNumX = 508, .i4BlockNumY = 382,
};

static u32 rs4_feature(struct rs4_sensor *s, MSDK_SENSOR_FEATURE_ENUM feature,
		       u8 *data, u32 *len)
{
	u64 *args = (u64 *)data;
	u32 *out = (u32 *)data;
	const struct rs4_mode *m = s->mode;
	u32 gain, fps, value = 0;
	int ret = 0;

	/* The internal resolution query supplies a two-word buffer without len. */
	if (!data || (!len && feature != SENSOR_FEATURE_GET_CROP_INFO))
		return ERROR_INVALID_PARA;
	switch (feature) {
	case SENSOR_FEATURE_CHECK_SENSOR_ID:
		if (*len < sizeof(*out))
			return ERROR_INVALID_PARA;
		*out = rs4_detect(s) ? s->id : U32_MAX;
		return *out == U32_MAX ? ERROR_SENSOR_CONNECT_FAIL : ERROR_NONE;
	case SENSOR_FEATURE_GET_CROP_INFO:
	case SENSOR_FEATURE_GET_VC_INFO:
	case SENSOR_FEATURE_GET_PDAF_INFO:
	case SENSOR_FEATURE_GET_MIPI_PIXEL_RATE:
	case SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ_BY_SCENARIO:
	case SENSOR_FEATURE_GET_PERIOD_BY_SCENARIO:
	case SENSOR_FEATURE_GET_DEFAULT_FRAME_RATE_BY_SCENARIO:
	case SENSOR_FEATURE_GET_SENSOR_PDAF_CAPACITY:
	case SENSOR_FEATURE_GET_SENSOR_HDR_CAPACITY:
	case SENSOR_FEATURE_GET_AWB_REQ_BY_SCENARIO:
	case SENSOR_FEATURE_GET_OFFSET_TO_START_OF_EXPOSURE:
		if (len && *len < 2 * sizeof(*args))
			return ERROR_INVALID_PARA;
		m = &s->modes[args[0] < s->count ? args[0] : 0];
		if (!args[1])
			return ERROR_INVALID_PARA;
		if (feature == SENSOR_FEATURE_GET_VC_INFO) {
			if (s != &gc)
				memcpy((void *)(uintptr_t)args[1], s == &hi ? &hi_vc : &jn_vc,
				       sizeof(hi_vc));
			break;
		}
		if (feature == SENSOR_FEATURE_GET_PDAF_INFO) {
			if (s != &gc && args[0] < s->count && args[0] != 3 && args[0] != 4 &&
			    !(s == &jn && args[0] == 8))
				memcpy((void *)(uintptr_t)args[1], s == &hi ? &hi_pd : &jn_pd,
				       sizeof(hi_pd));
			break;
		}
		if (feature == SENSOR_FEATURE_GET_CROP_INFO) {
			memcpy((void *)(uintptr_t)args[1], &m->crop, sizeof(m->crop));
			break;
		}
		if (feature == SENSOR_FEATURE_GET_MIPI_PIXEL_RATE)
			value = m->rate;
		else if (feature == SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ_BY_SCENARIO)
			value = m->pclk;
		else if (feature == SENSOR_FEATURE_GET_PERIOD_BY_SCENARIO)
			value = (m->frame << 16) | m->line;
		else if (feature == SENSOR_FEATURE_GET_DEFAULT_FRAME_RATE_BY_SCENARIO)
			value = m->fps;
		else if (feature == SENSOR_FEATURE_GET_OFFSET_TO_START_OF_EXPOSURE && s == &jn)
			value = 4900000;
		else if (feature == SENSOR_FEATURE_GET_SENSOR_PDAF_CAPACITY)
			value = (s != &gc && args[0] <= 2) || (s == &jn && args[0] == 5);
		*(u32 *)(uintptr_t)args[1] = value;
		break;
	case SENSOR_FEATURE_GET_PERIOD:
		if (*len < sizeof(*out))
			return ERROR_INVALID_PARA;
		*out = ((s->frame ?: m->frame) << 16) | m->line;
		*len = 4;
		break;
	case SENSOR_FEATURE_GET_PIXEL_CLOCK_FREQ:
		if (*len < sizeof(*out))
			return ERROR_INVALID_PARA;
		*out = m->pclk;
		*len = 4;
		break;
	case SENSOR_FEATURE_GET_BINNING_TYPE:
		if (*len < sizeof(*out))
			return ERROR_INVALID_PARA;
		*out = 1;
		*len = 4;
		break;
	case SENSOR_FEATURE_GET_LENS_DRIVER_ID:
		if (*len < sizeof(*out))
			return ERROR_INVALID_PARA;
		*out = U32_MAX;
		*len = 4;
		break;
	case SENSOR_FEATURE_GET_GAIN_RANGE_BY_SCENARIO:
		if (*len < 3 * sizeof(*args))
			return ERROR_INVALID_PARA;
		args[1] = 64;
		args[2] = s == &gc ? 1024 : 4096;
		break;
	case SENSOR_FEATURE_GET_BASE_GAIN_ISO_AND_STEP:
		if (*len < 3 * sizeof(*args))
			return ERROR_INVALID_PARA;
		args[0] = s == &jn ? 50 : 100;
		args[1] = s == &hi ? 4 : s == &jn ? 2 : 1;
		args[2] = s == &hi ? 3 : s == &jn ? 2 : 4;
		break;
	case SENSOR_FEATURE_GET_MIN_SHUTTER_BY_SCENARIO:
		if (*len < 3 * sizeof(*args))
			return ERROR_INVALID_PARA;
		args[1] = s == &hi ? 16 : 4;
		args[2] = s == &gc ? 1 : 2;
		break;
	case SENSOR_FEATURE_GET_FRAME_CTRL_INFO_BY_SCENARIO:
		if (*len < 3 * sizeof(*args))
			return ERROR_INVALID_PARA;
		args[1] = 1;
		args[2] = s == &jn ? 4 : 16;
		break;
	case SENSOR_FEATURE_SET_MAX_FRAME_RATE_BY_SCENARIO:
	case SENSOR_FEATURE_SET_VIDEO_MODE:
		if (feature == SENSOR_FEATURE_SET_MAX_FRAME_RATE_BY_SCENARIO) {
			if (*len < 2 * sizeof(*args))
				return ERROR_INVALID_PARA;
			if (args[0] >= s->count || &s->modes[args[0]] != m)
				break;
			fps = args[1];
		} else {
			if (*len < sizeof(u16))
				return ERROR_INVALID_PARA;
			fps = *(u16 *)data;
		}
		if (fps && s->opened) {
			s->min_frame = clamp_t(u32, div_u64((u64)m->pclk * 10, fps) /
					       m->line, m->frame, 65535);
			ret = rs4_set_frame(s, s->min_frame);
		}
		break;
	case SENSOR_FEATURE_SET_GAIN:
		if (*len < sizeof(u16))
			return ERROR_INVALID_PARA;
		gain = clamp_t(u32, *(u16 *)data, 64, s == &gc ? 1024 : 4096);
		if (s == &hi)
			ret = rs4_write(s, 0x050a, gain / 4 - 16, false);
		else
			ret = rs4_write(s, 0x0204, s == &gc ? gain * 16 : gain / 2, false);
		break;
	case SENSOR_FEATURE_SET_ESHUTTER:
		/* SENSOR_SYNC passes only a u16; normal HAL requests use u64. */
		if (*len < sizeof(u16))
			return ERROR_INVALID_PARA;
		ret = rs4_expose(s, *len >= sizeof(*args) ? args[0] : *(u16 *)data, 0);
		break;
	case SENSOR_FEATURE_SET_SHUTTER_FRAME_TIME:
		if (*len < 2 * sizeof(*args))
			return ERROR_INVALID_PARA;
		ret = rs4_expose(s, args[0], args[1]);
		break;
	case SENSOR_FEATURE_SET_STREAMING_SUSPEND:
		ret = rs4_stream(s, false);
		break;
	case SENSOR_FEATURE_SET_STREAMING_RESUME:
		/* A short resume request has no 64-bit shutter override. */
		if (*len >= sizeof(*args) && args[0])
			ret = rs4_expose(s, args[0], 0);
		if (!ret)
			ret = rs4_stream(s, true);
		break;
	default:
		break;
	}
	return ret ? ERROR_SENSOR_CONNECT_FAIL : ERROR_NONE;
}

/* The v1_1 callbacks carry no context pointer. Keep each sensor independent. */
#define RS4_CALLBACKS(tag, sensor) \
static u32 tag##_open(void) { return rs4_open(&sensor); } \
static u32 tag##_close(void) { return rs4_close(&sensor); } \
static u32 tag##_info(enum MSDK_SCENARIO_ID_ENUM id, MSDK_SENSOR_INFO_STRUCT *info, \
		      MSDK_SENSOR_CONFIG_STRUCT *cfg) { return rs4_info(&sensor, info); } \
static u32 tag##_resolution(MSDK_SENSOR_RESOLUTION_INFO_STRUCT *r) \
{ return rs4_resolution(&sensor, r); } \
static u32 tag##_feature(MSDK_SENSOR_FEATURE_ENUM f, u8 *data, u32 *len) \
{ return rs4_feature(&sensor, f, data, len); } \
static u32 tag##_control(enum MSDK_SCENARIO_ID_ENUM id, \
			 MSDK_SENSOR_EXPOSURE_WINDOW_STRUCT *win, MSDK_SENSOR_CONFIG_STRUCT *cfg) \
{ return rs4_control(&sensor, id); } \
u32 tag##_MIPI_RAW_SensorInit(struct SENSOR_FUNCTION_STRUCT **out) \
{ \
	static struct SENSOR_FUNCTION_STRUCT ops = { \
		tag##_open, tag##_info, tag##_resolution, tag##_feature, tag##_control, tag##_close, \
	}; \
	if (out) \
		*out = &ops; \
	return ERROR_NONE; \
}

RS4_CALLBACKS(HI5022Q, hi)
RS4_CALLBACKS(S5KJN1, jn)
RS4_CALLBACKS(GC08A8, gc)
