# OpenCode（HarmonyOS NEXT 桌面端适配版）

本仓库是 [anomalyco/opencode](https://github.com/anomalyco/opencode) 的 Fork —— 一款开源的 AI 编程智能体与桌面端开发工具。

本 Fork 在上游基础上重点新增了 **HarmonyOS NEXT / OpenHarmony（arm64-v8a）** 桌面客户端适配，包含原生 Rust 入口 crate（`packages/desktop/apps/ohos`）和运行鸿蒙应用所需的 HAP 壳工程（`ohos-app/`）。

<p align="center">
  <a href="https://opencode.ai">
    <picture>
      <source srcset=".github/assets/logo-ornate-dark.svg" media="(prefers-color-scheme: dark)">
      <source srcset=".github/assets/logo-ornate-light.svg" media="(prefers-color-scheme: light)">
      <img src=".github/assets/logo-ornate-light.svg" alt="OpenCode logo">
    </picture>
  </a>
</p>

[![OpenCode Terminal UI](services/site/public/v1/docs/assets/lander/screenshot.png)](https://opencode.ai)

## 本 Fork 主要改动

- **HarmonyOS NEXT 适配**：
  - 新增 `packages/desktop/apps/ohos` Rust 动态库入口 crate，对接鸿蒙窗口宿主与渲染管线。
  - 新增 `packages/desktop/apps/desktop/src/workspace/servers/sidecar/ohos.rs`，适配鸿蒙平台下的 sidecar 进程管理、CLI 发现、Shell 环境与窗口打开逻辑。
  - 新增登录 shell 环境快照（`/usr/bin/zsh -ilc` 采集，落应用数据目录，合入 sidecar / 终端 / agent 环境），沿用用户自己的 `devecocli`、`hvigorw` 等工具链。
  - 随包 `hdc-direct` 设备通道（`apps/desktop/assets/hdc-direct/`，TCP 直连设备 `hdcd`，不依赖 hdc server）；启动时在应用数据目录生成 `hdc` / `hdc-direct` 启动器与 zsh `ZDOTDIR` 垫片，解决应用沙箱内 `hdc` 无法列设备的问题。可用 `OPENCODE_OHOS_HDC_BRIDGE=0` 关闭。
  - 适配 `packages/desktop/crates/terminal/build.rs` 与 `packages/desktop/apps/desktop/src/shell/perf/process.rs` 的 `aarch64-unknown-linux-ohos` 目标构建。
- **HAP 壳工程（`ohos-app/`）**：包含 ArkTS 入口、状态栏托盘（`StatusBarTray.ets`）、输入法与原生桥接代码（`entry/src/main/cpp`、`entry/src/main/ets`）、资源文件与 Hvigor 构建配置（已移除本机签名证书与密码，使用前请在 DevEco Studio 中重新配置签名）。
- **依赖切换**：`packages/desktop/Cargo.toml` 中的 `[patch."https://github.com/anomalyco/rune"]` 已统一指向本人的 Rune Fork：[littlezhuxzz/rune](https://github.com/littlezhuxzz/rune)。

## 目录说明

- `packages/desktop/apps/ohos`：HarmonyOS NEXT 原生共享库 crate（编译产物用于 `ohos-app/entry/libs/arm64-v8a/librune_app.so`）
- `packages/desktop/`：基于 [Rune](https://github.com/littlezhuxzz/rune) 构建的跨平台原生桌面客户端工作区
- `ohos-app/`：HarmonyOS NEXT HAP 工程（使用 DevEco Studio 或 `hvigorw` 构建打包）

## 构建与运行

### 1. HarmonyOS NEXT 桌面客户端（arm64-v8a）

1. 确保已安装 HarmonyOS SDK（API 26）、`aarch64-unknown-linux-ohos` Rust 目标及对应的 `clang`/`clang++`/`llvm-ar` 工具链。
2. 如 `packages/desktop/.cargo/config.toml` 中的 `linker` 及 `CC_`/`CXX_`/`AR_`/`CFLAGS_`/`CXXFLAGS_` 路径与本机不同，请按本机实际 SDK 路径调整。
3. 在 `packages/desktop` 目录下编译原生共享库，并将产物复制为 `ohos-app/entry/libs/arm64-v8a/librune_app.so`：

```sh
cd packages/desktop
cargo build --release --target aarch64-unknown-linux-ohos -p opencode-ohos
```

4. 使用 DevEco Studio 打开 `ohos-app/`（或配置签名后执行 `hvigorw assembleHap`）：
   - 在 `ohos-app/build-profile.json5` 或 DevEco Studio 的 **File → Project Structure → Signing Configs** 中配置你自己的调试/发布签名。
   - 构建并安装 HAP 到 HarmonyOS NEXT 设备或模拟器即可运行。

### 2. 上游 CLI 与桌面端安装

如需使用上游官方发布的 CLI 或其他平台桌面端，请参考：

```bash
# 官方脚本安装
curl -fsSL https://opencode.ai/v2/install | bash

# 包管理器
npm i -g @opencode/cli@latest
brew install anomalyco/tap/opencode-v2
mise use -g opencode
nix run github:anomalyco/opencode
```

其他平台桌面端下载见 [opencode.ai/download](https://opencode.ai/download)。

## 上游与说明

- 原始上游项目：[anomalyco/opencode](https://github.com/anomalyco/opencode)
- 底层 UI 引擎 Fork：[littlezhuxzz/rune](https://github.com/littlezhuxzz/rune)
- 其他语言版本的上游 README 仍保留在仓库根目录（`README.*.md`）。
- 许可协议请参见仓库根目录的 `LICENSE` 文件。
