/* SPDX-License-Identifier: GPL-2.0 */
#ifndef S666LN_TRAN_CONTROLLER_H
#define S666LN_TRAN_CONTROLLER_H

struct input_dev;
struct tran_ts;

/* Shared across modules: indirect calls must match the CFI type exactly. */
struct tpd_ops {
	int (*gesture_status)(void);
	int (*gesture_switch_status)(int type);
	int (*gesture_translate)(unsigned int hw_id);
	int (*get_ps_state)(unsigned int *data);
	int (*report_ps_event)(void);
	void (*controller_init_finish)(void);
};

struct tran_controller_ops {
	int (*init)(void);
	void (*suspend)(int arg);
	void (*resume)(int arg);
	void (*set_ts_mode)(int cmd, int value);
	int (*get_firmware_version)(void);
	int (*get_base_version)(void);
	int (*get_ic_version)(void);
	int (*tp_selftest)(void);
	int (*get_selftest_data)(char *buf);
	int (*selftest_open)(void *inode, void *file);
};

struct tran_controller_ext_ops {
	void (*tp_reset_level)(int on);
	void (*resume_by_ddi)(void);
};

struct tran_controller {
	const char *ic;
	const char *vendor;
	const unsigned char *gesture_map;
	void *selftest_data;
	const char * const *ic_list;
	struct input_dev *input_dev;
	struct tran_controller_ops *ops;
	struct tran_controller_ext_ops *ext_ops;
	struct tran_ts *ts;
};

int register_ts_controller(struct tran_controller *controller);
void tran_controller_ready(struct tran_controller *controller, bool ready);
unsigned int tran_resolution(struct tran_controller *controller);
#endif
