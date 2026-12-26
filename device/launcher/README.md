# launcher — 轻量替换 launcher

部署为 `/var/upgrade/launcher`（PATH 中优先于原厂 `/usr/bin/launcher`）。

## 作用

- 作为 manager 管理的 `launcher` 进程注册 applib，保持 launcher 存活
- 不再绘制原厂桌面：自定义桌面/时钟由 `xclock` 接管，`xclock` 不再 SIGSTOP/SIGCONT 原厂 launcher
- 通过 `/tmp/xclock_launcher_cmd` 接收官方应用模块名（`setting` / `browser` / `wechat` 等），
  调用 `applib_run_module()` 在当前进程加载原厂 `/usr/lib/<name>.so`，退出后返回自定义桌面
- 通过 `/tmp/xclock_launcher_ready` 通知 xclock 已进入替换模式
- 子进程 `lw` 每 100ms 向 `/launcher_mq` 发空消息唤醒阻塞中的 `get_msg()`，以便及时检查命令文件
- 使用独立日志 `/var/upgrade/launcher.log`

## 文件

- `src/launcher.c`：源码
- `prebuilt/launcher`：预编译 ARM/uClibc 二进制
