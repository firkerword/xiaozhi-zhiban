# P0 改动说明（JSON 解析边界 / 响应转义 / 安全拷贝）

## 改动文件

- `device/assistant/include/json_util.h`（新增）
  - 零分配、长度受限的 JSON 解析/转义接口。
- `device/assistant/src/json_util.c`（新增）
  - 不依赖 `'\0'` 结尾、正确处理字符串与转义、限制最大深度 `JSON_MAX_DEPTH=24`。
  - 对象成员查找只匹配直接成员，提供递归查找（仅用于 OTA 响应）。
  - 整数解析带溢出检查；字符串支持 `\uXXXX` 与代理对转 UTF-8；转义输出安全截断。
- `device/assistant/src/mcp_handler.c`
  - 删除 `memmem` 全文搜索和 `atoi` 越界读；MCP/IoT 按 JSON 层级取值。
  - `send_mcp_response` / `send_mcp_error` 对文本做 JSON 转义，检查 `snprintf` 返回值，超长/截断时放弃发送而不是发送非法 JSON。
  - `tools/list`、`initialize` 响应截断时不再发送越界 `n`。
- `device/assistant/src/protocol_handler.c`
  - `proto_find_json_str` / `proto_find_json_int` 改为调用 `json_util`。
  - `handle_hello_message` 的 `audio_params` 改为按层级读取 `sample_rate` / `frame_duration`，去掉 `memmem + atoi`。
- `device/assistant/src/config_manager.c`
  - OTA 响应解析改为 `json_find_key_recursive`，不再被字符串内容或深层的伪键误导。
  - 剩余 `strncpy` 改为 `snprintf` 保证 `'\0'` 结尾。
- `device/assistant/build.sh`
  - 增加 `json_util.o` 编译与链接。
- `device/assistant/tests/test_json_util.c`（新增）
  - 宿主端 12 组测试：无 NUL 精确长度缓冲区、键名不误命中、字符串内括号/转义、Unicode/代理对、数组/嵌套、数字边界与溢出、畸形/截断、深度上限、递归查找、转义截断、全前缀截断扫描、5000 次确定性随机输入。
  - 额外在截断结果上验证了 UTF-8 边界与转义合法性。

## 验证结果

宿主端（Zig 0.13 `zig cc`，x86_64 Windows）：

```powershell
zig cc -std=c99 -Wall -Wextra -Werror -I..\include -o test_json_util.exe test_json_util.c ..\src\json_util.c
.\test_json_util.exe
# ALL 12 CASES PASSED
```

交叉编译语法/目标文件检查（Zig `arm-linux-musleabihf`，Cortex-A5）：
- `json_util.c`、`protocol_handler.c`、`config_manager.c` 均通过 `-Wall` 编译。
- `mcp_handler.c` 仅因 musl 与设备 uClibc 的 `struct input_event.time` 成员差异无法直接在该替身环境下编译；将该无关字段临时替换为 `memset` 后 `-Wall` 编译通过，说明本次 JSON 改动本身无语法/类型错误。

> 尚未构建完整 `sair` 或部署到设备：完整链接需要设备的 uClibc 交叉工具链（`build.sh` 默认的 `arm-buildroot-linux-uclibcgnueabi-gcc`），且部署前需要确认。合并到设备前建议在 Linux/WSL 执行 `cd device/assistant && bash build.sh`。
