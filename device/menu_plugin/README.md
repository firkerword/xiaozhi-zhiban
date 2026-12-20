# launcher 菜单插件

通过独立 `.so` 插件 + 开机 bind mount 改造原厂 launcher 菜单入口，不修改只读系统分区。

## 已改造入口

- 微聊：保留原厂微聊应用与界面（不再覆盖 `/usr/lib/wechat.so`，恢复原版样式）
- 推荐 → 时钟（时钟设置界面）
- AI课件 → AI助手（语音唤醒）
- 售后 → 闹钟（番茄闹钟界面，展示当前时间、即将到来的闹钟/倒计时/提醒）
- 收藏 → 风格（切换下一款时钟风格）

原厂 launcher 的 12 个菜单卡片固定在 `launcher.res` 资源中，未改造入口无法通过本插件安全隐藏。

## 文件

- `src/`：插件源码（`xclock_settings.c` / `assistant_wake.c` / `alarm_open.c` / `show_clock.c` / `next_style.c`）
- `prebuilt/`：预编译 `.so` 及标签资源 `launcher_zh_CN.str`、`launcher_zh_CN.stage3.str`
- `menu_plugin_apply.sh`：开机挂载与自动回滚脚本

## 部署

推荐直接运行仓库根目录的 `install.py` / `install.bat` 一键安装。手动部署时将 `prebuilt/` 里的文件复制到设备 `/var/upgrade/menu_plugin/`，将 `menu_plugin_apply.sh` 复制到 `/var/upgrade/menu_plugin_apply.sh` 并在 `/var/upgrade/test.sh` 末尾加入：

```sh
/var/upgrade/menu_plugin_apply.sh
```

重启后需要依次点击 **时钟、AI助手、闹钟、风格** 四个入口生成确认标记；未全部确认时下次启动自动回滚对应阶段。微聊入口不再由本插件改造。
