# radio — 小智收音机控制工具

部署为 `/var/upgrade/radioctl`。

## 作用

- 通过原厂 `libsmart_player_api.so` 控制 `smart_player` 播放网络电台（olmedia 模式）
- 供 `xclock` 的收音机界面按需调用，不常驻内存
- 自动切换到 `olmedia` 模式后设置直播 HLS 地址并播放，避免智能助手 TTS 使用后模式不一致
- 支持 `play <url>` / `pause` / `stop` / `status`（输出 `mode status volume`）

## 文件

- `src/radioctl.c`：源码
- `prebuilt/radioctl`：预编译 ARM/uClibc 二进制
