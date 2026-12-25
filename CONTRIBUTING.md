# Contributing to MacDock

感谢你关注并愿意参与 **MacDock**（原生 C++20 Windows 液态玻璃 macOS 桌面套件）的开源共建！

## 开发环境要求

- **操作系统**：Windows 10 (1903+) / Windows 11 x64
- **编译器**：Visual Studio 2022（或 Visual Studio 2022 Build Tools，勾选「使用 C++ 的桌面开发」与 Windows 10/11 SDK）
- **构建工具**：CMake 3.25+ 与 Ninja

## 本地编译与测试

```powershell
# 编译 Release 版本并自动执行全套单元测试（LayoutTests 沙箱隔离于 %TEMP%，不会修改本机真实配置）
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

## 代码规范与安全红线

1. **零警告编译**：所有代码必须在 MSVC `/W4 /permissive- /utf-8 /std:c++20` 下保持 **0 警告**。
2. **零外部运行时依赖**：保持静态 CRT (`/MT`) 与 Control Flow Guard (`/guard:cf`)，严禁引入重型第三方运行时或污染 MIT 协议边界的静态链接库。
3. **单测沙箱隔离**：新增功能或缺陷修复请尽量在 `tests/LayoutTests.cpp` 补充纯逻辑或沙箱隔离回归用例，所有文件读写均应通过 `MACDOCK_DATA_DIR` 隔离。
4. **隐私与防砖守则**：
   - 严禁覆盖已有用户的 `config.json` 布局与隐藏偏好；
   - 涉及任务栏隐藏或工作区修改的逻辑，必须确保退出或异常崩溃后可 100% 无损恢复 Windows 原生任务栏；
   - 严禁在日志、配置导出或代码提交中暴露明文凭据或个人本机路径。

## 提交 Pull Request

1. Fork 本仓库并从 `main` 拉取功能分支（如 `feat/xxx` 或 `fix/xxx`）。
2. 确保本地执行 `build.ps1` 编译通过且 `LayoutTests` 100% PASS。
3. 清晰描述改动背景、验证方式与影响范围，发起 Pull Request。
