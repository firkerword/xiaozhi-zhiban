# 智伴 1X 固件与组件升级指南

> 本文档随仓库维护；发布新组件时同步更新版本号、prebuilt 产物与这里的步骤。

适用设备：智伴 1X（GS705B，`192.168.1.143` 示例地址）。所有组件只部署到 `/var/upgrade`，不修改只读原厂系统分区。

## 先看结论：日常升级只需要 Web 一键更新，不用刷机

| 你要升级的内容 | 推荐方式 | 是否需要电脑刷机/重启 |
|---|---|---|
| xclock 内核、开机动画、联网提示音、时钟网页、收音机插件 | 设备网页 `:8080` →「系统」→「检查更新 / 更新全部」，或 `:8090` →「时钟内核更新」 | 不需要刷机；xclock 自动短暂重启，设备不重启 |
| launcher（replacement launcher） | 随上述一键更新自动下发 | 不需刷机；**重启设备一次后生效**（更新后会弹窗提示，可不立即重启） |
| sair 语音助手 | `:8080` 系统更新「更新全部」/ `upgrade.py` | 热更新，PID 不变，无需重启 |
| xwebd 设备控制台 | `:8080` 系统更新「更新全部」/ `upgrade.py` | 自动重启设备（约 20-40 秒恢复） |
| 插件/表情包 | `:8080`「插件」页在线安装/更新 | 无需刷机 |
| 首次安装 / 完整重装 / 恢复原厂 | 电脑端「1. 一键刷机」（`install.py` / `tool.bat`） | 需要；会清空 `/var/upgrade` 旧改造 |

> 设备端「系统」页已写明一键更新说明：点「检查更新」→「更新全部」即可；xclock 更新立即生效，launcher 更新会询问是否立即重启（不重启则下次开机生效）。

## 一键工具（推荐，菜单式操作）

在仓库根目录双击 `tool.bat`（Linux/macOS 运行 `python3 tool.py`），按菜单序号选择：**1. 一键刷机**（仅首次安装/完整重装/恢复原厂）、**2. 一键更新**（无线更新，不刷机）、**3. 异常修复**（语音唤醒没反应 / 固件反复重启）、**4. 设备检查/诊断**（只读）、**5. 设置设备 IP**、**6. 帮助**、**0. 退出**。其中“一键刷机”默认会清空 `/var/upgrade` 旧改造回原厂状态后再刷入（不备份旧数据，需 `--keep-data` 才保留旧版备份模式）；“2. 一键更新”调用下面的 `upgrade.py` 无线更新，保留现有数据和配置，xclock/launcher/sair/xwebd 中 xclock、sair、xwebd 热更新，launcher 更新后重启设备一次生效；“设备检查/诊断”为只读诊断不会修改设备。也支持命令行：`python tool.py update --host <设备IP>`。

## 一键热升级（推荐，日常升级用这个）

**首选设备网页一键更新**：浏览器打开 `http://<设备IP>:8080/` →「系统」→「检查更新」→「更新全部」；或 `http://<设备IP>:8090/` →「时钟内核更新」→「更新时钟内核」。无需电脑刷机，按 MD5/HTML 下载最新组件，并自动处理 xclock 重启；launcher 有变化时提示重启设备一次生效。

仓库根目录也可执行电脑端无线一键更新（无需重启设备，launcher 更新后下次重启生效）：

```text
python upgrade.py --host <设备IP>
# 或 Windows 双击 upgrade.bat，按提示输入设备 IP
# 只检查将更新哪些文件：python upgrade.py --host <设备IP> --dry-run
# 强制重传全部组件：    python upgrade.py --host <设备IP> --force
# 升级后不自动打开浏览器：加 --no-open
```

升级/安装完成后会自动等待设备上线并打开浏览器进入 Web 控制页面（`http://<设备IP>:8080/`）。

脚本自动完成：

1. 连接设备（Telnet + xwebd）；若设备处于休眠模式，自动临时关闭休眠，升级结束后恢复开关。
2. 若 `sair` 正在对话，自动中止并等待回到 `Idle`。
3. 检查 `/var/upgrade` 可用空间。
4. 按 MD5 只上传有变化的组件：xclock 网页/预览图、xclock 二进制、sair、xwebd、wakecfg、电量提示音等。
5. 依次执行：重启 xclock（supervisor 自动拉起）→ `sair` 热更新（PID 不变，校验版本和 MD5 后删除 `sair_backup`）→ 最后备份并替换 xwebd、自动重启（失败自动回滚 `xwebd.bak`）。
6. 输出升级结果；没有变化的文件会跳过，不会重复覆盖。

升级完成后验证即可：设备 `:8080`、时钟 `:8090`、`/api/assistant/status` 版本正确、插件页正常（xwebd 重启后 eyes 最慢约 30 秒重新上线）。

> 只有首次安装（设备还没有 xwebd）或需要重装启动项/菜单插件/wxbridge 时才需要使用 `install.py`。下面的手动步骤保留用于排查或单组件升级。

## 一、升级方式总览

| 组件 | 路径 | 升级方式 |
|---|---|---|
| HA 控制台 `xiaozhi-console` | Home Assistant 加载项 | HA 加载项商店更新 + 重启加载项 |
| `sair` 语音助手 | `/var/upgrade/sair` | 上传 `sair_new` → `/api/assistant/upgrade` 热更新（PID 不变） |
| `xclock` 待机时钟 | `/var/upgrade/clock/xclock` | 上传替换二进制 → `kill -TERM` 由 supervisor 2 秒后自动重启 |
| `xclock` 网页 | `/var/upgrade/clock/web/index.html` | 单独上传覆盖（不在 xclock 二进制里） |
| `xwebd` 设备控制台 | `/var/upgrade/xwebd` | 上传替换 → 杀掉旧进程后重新执行 `./xwebd -d` |
| 插件 / 表情包 | `/var/upgrade/plugins`、`/var/upgrade/eyes` | 在控制台「插件」页从插件仓库在线安装/更新 |
| 配置分区（唤醒词/本地命令） | NAND 配置分区 | `/var/upgrade/wakecfg`，或 `:8090` / 控制台设置页修改并重启生效 |

> 完整全量更新也可以使用仓库根目录脚本：
> `python install.py --host <设备IP> --no-reboot`（先 `--dry-run` 查看会写入哪些文件；配置修改前建议先备份）。

## 二、升级前检查

1. 确认设备不是休眠状态：休眠中 `sair` / `launcher` 被 SIGSTOP，热更新不会执行。先点击屏幕或按唤醒键退出休眠（或临时在 `:8090` 关闭休眠模式）。
2. 确认 `sair` 处于 `Idle`，不要正在语音对话/TTS 播报时升级。
3. 查看 `/var/upgrade` 可用空间（约 10MB 分区，上传过程需要临时空间）：
   ```sh
   df -k /var/upgrade
   ```
   空间不足时先删除旧备份（如 `/var/upgrade/sair_backup`）和临时文件；建议至少留 2MB 以上。
4. 需要时备份关键配置/状态：
   ```sh
   cp /var/upgrade/clock/xclock.conf /var/upgrade/xclock.conf.bak
   cp /var/upgrade/xwebd_persist.conf /var/upgrade/xwebd_persist.conf.bak 2>/dev/null
   ```
   `/var/upgrade/sair_backup` 只在升级成功后删除，升级失败时可回滚。

## 三、单项升级步骤

### 1. 升级 HA 控制台

- 在 HA「设置 → 加载项 → 小智控制台」点击更新，等待重建镜像完成，然后重启加载项。
- 若控制台改动只涉及静态页面，发布前同步修改：
  - `panel/config.yaml` 的 `version`
  - `panel/hub/static/index.html`（或旧版 `panel/static/index.html`）里的 `?v=` 缓存参数
- 更新完成后浏览器 `Ctrl+F5` 强刷。控制台 Dockerfile 包含 `ffmpeg`（用于微聊 AMR 语音转 WAV），加载项更新时自动安装。

### 2. 升级 `sair`（热更新，推荐）

本地构建后产物在 `device/assistant/prebuilt/sair`，版本号在 `device/assistant/.version`。

先上传为 `sair_new`（HTTP 原始上传，`X-Filename: sair_new`），再触发升级：

```sh
curl -X POST --data-binary @sair \
  -H "X-Filename: sair_new" \
  -H "Content-Type: application/octet-stream" \
  http://<设备IP>:8080/api/upload

curl -X POST http://<设备IP>:8080/api/assistant/upgrade \
  -H "Content-Type: application/json" \
  -d "{}"
```

预期返回 `{"ok":true,"method":"hot_update"}`。设备端流程：`sair` → `sair_backup`，`sair_new` → `sair`，通知进程 `execvp` 重启（PID 不变）。

验证并清理：

```sh
curl -s http://<设备IP>:8080/api/assistant/status
# 确认 running=true、state=Idle、version=新版本
rm -f /var/upgrade/sair_backup
```

失败回滚：把 `sair_backup` 重新作为 `sair_new` 上传后再次触发 upgrade，或恢复为 `/var/upgrade/sair` 后重启。

### 3. 升级 `xclock` 与时钟网页

```sh
# 上传二进制（约 1.5MB；注意 /var/upgrade 临时空间）
curl -X POST --data-binary @xclock \
  -H "X-Filename: clock/xclock_new" \
  -H "Content-Type: application/octet-stream" \
  http://<设备IP>:8080/api/upload

# 上传网页（如本次改了 web/index.html）
curl -X POST --data-binary @index.html \
  -H "X-Filename: clock/web/index.html" \
  -H "Content-Type: application/octet-stream" \
  http://<设备IP>:8080/api/upload

# 设备上替换并重启（supervisor 会在 2 秒后自动拉起）
mv -f /var/upgrade/clock/xclock_new /var/upgrade/clock/xclock
chmod 755 /var/upgrade/clock/xclock
kill -TERM $(pidof xclock)
```

验证：

```sh
curl -s http://<设备IP>:8090/api/status
curl -s http://<设备IP>:8090/api/styles
tail -n 8 /var/upgrade/clock/clock.log
```

- `xclock.conf` 默认保留；如需新增/修改配置项，用最小改动追加（例如 `printf '\nKEY=VALUE\n' >> ...`），不要覆盖用户已有配置。
- 旧配置中的 `ENTER_TRIGGER` 等废弃项会在下次保存时自动清理。
- 时钟网页改动不重新编译二进制就不会生效，必须单独上传 `/var/upgrade/clock/web/index.html`。
- 若升级时处于休眠模式，`xclock` 收到 `SIGTERM` 会在退出清理中恢复 CPU 频率并唤醒 `sair`/`launcher`，随后 supervisor 启动新版。

### 4. 升级 `xwebd` 设备控制台

`xwebd_web.h` 由 `web/index.html` 生成并编入二进制；修改网页后必须重新生成头文件再编译。

```sh
curl -X POST --data-binary @xwebd \
  -H "X-Filename: xwebd_new" \
  -H "Content-Type: application/octet-stream" \
  http://<设备IP>:8080/api/upload
```

设备上先替换文件，再分别执行停止和启动（不要在前面还有 xwebd 运行时重复启动）：

```sh
mv -f /var/upgrade/xwebd_new /var/upgrade/xwebd
chmod 755 /var/upgrade/xwebd
kill $(pidof xwebd)
sleep 1
cd /var/upgrade && ./xwebd -d
sleep 3
```

验证：

```sh
curl -s -o /dev/null -w "%{http_code}\n" http://<设备IP>:8080/
curl -s http://<设备IP>:8080/api/plugins
curl -s http://<设备IP>:8080/api/plugin/eyes/status
tail -n 10 /var/upgrade/xwebd.log
```

插件由 xwebd 自动拉起；`eyes` 首次探测间隔最长约 30 秒才显示 online，属正常现象。

### 5. 升级插件 / 表情包 / 配置分区

- 页面插件、表情包风格包：控制台「插件」页从插件仓库安装/更新即可，无需手动覆盖文件。
- 唤醒词与本地命令存于 NAND 配置分区，使用 `/var/upgrade/wakecfg` 读写：
  ```sh
  /var/upgrade/wakecfg get LOCAL_COMMAND_WORD
  /var/upgrade/wakecfg setkey LOCAL_COMMAND_WORD '<词表>'
  ```
  修改后需触发一次 `sair` 热更新或重启设备才重新加载。
- 修改配置分区前先 `get` 记录原值；不要用脚本整段覆盖配置。

## 四、发布新版本时的仓库同步清单

1. 修改代码并提升版本号：
   - `sair`：`device/assistant/.version`，重新生成 `device/assistant/prebuilt/sair`
   - `xclock`：`device/xclock/prebuilt/xclock`；网页改 `web/index.html`
   - `xwebd`：`web/index.html` → 重新生成 `include/xwebd_web.h` → 重新生成 `prebuilt/xwebd`
   - 控制台：`panel/config.yaml` 版本 + 静态资源 `?v=`
2. 本地验证编译通过；有设备时按上面步骤热更新后检查接口/日志/页面。
3. 提交并推送到 GitHub：
   - `xiaozhi-zhiban-contrib`
   - `xiaozhi-console`

## 五、常见问题

- **热更新没有生效**：检查设备是否处于休眠模式（点屏/唤醒键退出）；确认 `/api/assistant/status` 的 `pid` 未变但 `version` 已更新；查看 `xiaozhi.log` 的 `[OTA]` 日志。
- **上传失败 / 空间不足**：删除 `/var/upgrade/sair_backup`、旧日志或临时文件后重试；上传过程会在 `/var/upgrade` 生成临时文件。
- **xwebd 起不来**：先确认没有重复启动造成端口占用，`ps w | grep xwebd` 查看进程；再单独执行 `cd /var/upgrade && ./xwebd -d` 并查看 `xwebd.log`。
- **xclock 改网页不生效**：网页是独立文件 `/var/upgrade/clock/web/index.html`，需要重新上传并强刷浏览器。
- **控制台页面数字空白/布局异常**：确认已更新到最新控制台版本并强刷（`?v=` 缓存参数已更新）。
