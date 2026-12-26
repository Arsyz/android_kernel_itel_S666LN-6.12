/* SPDX-License-Identifier: GPL-2.0 */
#ifndef RS4_FS1599_H
#define RS4_FS1599_H

#include <sound/control.h>

int rs4_fs1599_power(bool on);
int rs4_fs1599_dwl_get(int gpio);
void rs4_fs1599_dwl_put(int gpio);
bool rs4_fs1599_camera_avdd_begin(bool on);
void rs4_fs1599_camera_avdd_end(void);
int rs4_fs1599_get(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val);
int rs4_fs1599_put(struct snd_kcontrol *ctl, struct snd_ctl_elem_value *val);

#endif
