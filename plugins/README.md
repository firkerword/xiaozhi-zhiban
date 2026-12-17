# 智伴 1X 云端插件仓库

插件统一放在主仓库根目录 `plugins/` 下，设备端按需安装，不依赖 Home Assistant；HA 小智控制台只是可选缓存/配置界面。

## 目录结构

```text
plugins/
  index.json                 # 插件索引（控制面板/脚本读取）
  wakecfg/
    manifest.json
    xwplug-wakecfg           # ARM uClibc 插件二进制
```

后续插件：

- `eyes-pixel/`：像素眼 SWF 样式包
- `menu-pack/`：launcher 菜单入口插件合集
- `chat/`：家庭聊天设备端 UI / 桥接
- `eyes-neon/`、`eyes-neko/` 等眼睛风格

## 安装方式（无 HA 也可用）

### 方式一：设备端直接拉取（设备可访问 GitHub）

1. 从 `index.json` 找到插件 `file` 和 `sha256`
2. 下载插件文件到设备 `/var/upgrade/xwplug-<name>.tmp`
3. 调用 xwebd 安装接口：

```sh
curl -X POST http://<设备IP>:8080/api/plugins/install \
  -H 'Content-Type: application/json' \
  -d '{"name":"wakecfg","path":"/var/upgrade/xwplug-wakecfg.tmp"}'
```

也可以直接把文件上传到 `/var/upgrade/plugins/xwplug-<name>`，xwebd 网关会自动发现并启动。

### 方式二：电脑 Panel 下载后上传

适合设备不能直接访问 GitHub 的环境：Panel 或手动下载插件文件，通过 ADB push 或 xwebd 上传到设备，再调用 `/api/plugins/install`。

安装后通过 xwebd 访问插件接口：

```text
GET  http://<设备IP>:8080/api/plugin/wakecfg/config
POST http://<设备IP>:8080/api/plugin/wakecfg/config
```

设备自带网页 `http://<设备IP>:8090/` 已内置「唤醒词设置」入口，手机在同一局域网可直接打开使用，不依赖 HA。

## 眼睛风格插件（eyes-karen）

- 管理插件：`xwplug-eyes`（源码 `device/xwebd/plugins/xwplug_eyes.c`），安装为 `/var/upgrade/plugins/xwplug-eyes`
- 风格目录：`/var/upgrade/eyes/karen/`，内含 `files.list` 和与 `/usr/local/resource/swf/` 对应的 SWF 文件
- 激活/恢复：

```sh
curl -X POST http://<设备IP>:8080/api/plugin/eyes/apply -H 'Content-Type: application/json' -d '{"style":"karen"}'
curl -X POST http://<设备IP>:8080/api/plugin/eyes/reset
curl http://<设备IP>:8080/api/plugin/eyes/status
```

风格文件只做 bind mount，不修改只读系统分区；重启后 `xwplug-eyes` 会按 `/var/upgrade/xwplug_eyes.conf` 自动恢复，失败不影响原厂动画。`plugins/eyes-karen/stickers/` 提供 18 张 PNG 表情包，可单独用于聊天表情。

## 编译 wakecfg 插件

源码在 `device/xwebd/plugins/xwplug_wakecfg.c`，会随 `device/xwebd/build_plugins.sh` 一起编译。编译产物复制到 `plugins/wakecfg/xwplug-wakecfg` 并更新 `index.json` 中的 `sha256` 即可。
