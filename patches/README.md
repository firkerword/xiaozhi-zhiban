# 补丁说明

- `assistant-p0.patch`：相对上游 `develop` 分支 `device/assistant/` 的 P0 健壮性改动（新增 `json_util`、修改 `protocol_handler.c` / `mcp_handler.c` / `config_manager.c` / `build.sh`、新增 `tests/test_json_util.c`）。在仓库根目录执行：

  ```sh
  patch -p1 < patches/assistant-p0.patch
  ```

- 待机时钟 `xclock` 是全新目录 `device/xclock/`，直接随仓库文件发布，不包含在文本补丁中。
