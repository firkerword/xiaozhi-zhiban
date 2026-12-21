#ifndef GRAVITY_SENSOR_H
#define GRAVITY_SENSOR_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 启动重力感应（加速度计 /dev/input/event1）监听线程。
 * 阻塞读取 evdev 事件，静止时无事件、不唤醒 CPU；检测到明显摇晃时写
 * /tmp/xiaozhi_wakeup_trigger，联动小智语音唤醒/打断/停歌。
 * 可在 /var/upgrade/gravity.conf 配置 ENABLE / SHAKE_THRESHOLD / COOLDOWN_MS。
 * @return 0=线程已启动（传感器节点由线程重试打开）, -1=失败
 */
int gravity_sensor_start(void);

/**
 * 读取最近一次重力感应数据。
 * @return 1=数据有效，0=不可用
 */
int gravity_sensor_get(int *x, int *y, int *z, int *magnitude,
                       unsigned int *shake_count, int *last_shake_age_ms);

#ifdef __cplusplus
}
#endif

#endif /* GRAVITY_SENSOR_H */
