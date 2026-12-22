# AGENTS.md

这份文件写给在 `citra/2104` 仓库工作的 agent，记录编译、产物归档与修改约定。

## 编译与产物归档约束

- 构建目录：`build/`（Visual Studio 17 2022，Release 配置，目标 `tests`、`citra`、`citra-qt`）。
- **编译产物必须按短 commit ID 归档到 `build/bin/<短_commit_id>/` 目录**：
  - `<短_commit_id>` 由 `git rev-parse --short HEAD` 获取（例如 `53ec671fd`）。
  - 若工作区存在未提交改动，目录名附加 `-dirty` 后缀（例如 `build/bin/53ec671fd-dirty/`）；提交后再归档到新的 `<短_commit_id>` 目录。
  - 每次 Release 编译完成后，将可独立运行的文件（`citra-qt.exe`、`citra.exe`、`tests.exe`、全部运行时 `*.dll`、`qt.conf` 及 `plugins/` 目录，不含 `.pdb` 符号文件）复制到 `build/bin/<短_commit_id>/`，避免不同版本在 `build/bin/Release/` 下互相覆盖，便于版本对比测试。

## 架构与兼容性约束

- **零客机内存修改**：MHXX 60 FPS 修复仅通过 `MemoryReadCode` 虚拟取指拦截 + 私有 SVC + 未映射虚拟跳板（`0x000F0000+`）实现，严禁修改客机内存或 `.text` 洞区（`0x00BF2500..0x00BF3000`）。
- **存档 100% 兼容 Citra 2104**：禁止改动 `CoreTiming`、`GPU`、`LDR::RO`、`ARM_Interface`、`Core::System` 等任何类的 Boost `serialize()` 字段布局。
- **Shell 约定**：Windows PowerShell 5.1 使用 `;` 与 `$LASTEXITCODE`，不使用 `&&`/`||`。
