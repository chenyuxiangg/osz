# OSZ 仓库约定

## 开发环境

- 由仓库根的 `.portico/env.toml` 提供：cmake 4.0.3、riscv-none-elf 15.2.0、QEMU；
  `OSZ_CROSS_*` / `QEMU_PATH` 已注入，`cmake` / `riscv-none-elf-gcc` / `qemu-system-riscv32`
  直接在 PATH 上。
- 不要重新安装或迁移工具链；缺工具先看 `env_status`，必要时 `env_step` 或找部署方。
- 宿主单测依赖的 gtest / pkg-config / ninja 已由部署方装好。

## 提交与分支

- 一特性一分支，合入 main 用 `git merge --no-ff`。
- 提交信息用单行长消息：`类型：Feature|Fix 本次修改一句话说明：… 测试用例说明：… 测试报告：… 遗留问题：…`。
- 提交owner一定要是 chenyuxiangg

## 测试工具

- 体系结构强相关的代码修改：使用 riscv-sim skill跑相关测试用例，例如中断、调度、启动相关的代码修改。
- 非体系结构相关的代码修改：使用google Test框架在宿主上直接测试，例如内存分配算法，IPC代码、调度算法等。

## 开发要求

任何代码修改前都要做影响分析，根据影响分析输出测试用例，采用TDD的方式进行开发。

## 测试对照

当riscv-sim测试与预期不符时，应使用qemu 的virt开发板进行对照测试。