## 本地构建

使用 Visual Studio 2022 的 MSVC x64 工具链、Windows SDK、CMake 和 Ninja。在源码根目录打开 PowerShell，执行以下命令构建客户端、运行 CTest 并生成安装包。

~~~powershell
$env:CMAKE_BUILD_PARALLEL_LEVEL = '6'
.\package_release.ps1 -Version 4.3.1 -SkipWebsiteSync
~~~

安装包位于 dist 目录。不要同时运行两套程序坞。解压运行版本与已安装版本使用相同的 MacDock 用户配置，未实现数据隔离。

项目署名为爱运动的Cc。许可和组件来源见 LICENSE 与 THIRD_PARTY_NOTICES.md。

如需从安装包中提取完全一致的解压版，可用 Python 3.12 在源码根目录运行以下命令。仅静态读取安装程序的 ZIP 资源。

~~~powershell
python -I -B tools/export_portable.py
~~~

在 build 之外保留独立的配置目录构建诊断版。正式交付使用默认关闭 MACDOCK_INTERNAL_VERIFY 的构建。

## 隔离测试

如需复跑，请在已加载 MSVC x64 环境的 PowerShell 中进入纯英文路径的源码目录，使用全新目录单独构建诊断程序。工具仅接受包含隔离标识的诊断文件，创建新的临时配置和非活动桌面。请勿将诊断程序加入安装包。

~~~powershell
cmake -S . -B probe -G Ninja -DCMAKE_BUILD_TYPE=Debug -DMACDOCK_INTERNAL_VERIFY=ON
cmake --build probe --target MacDockIsland MacDock FusionTests
.\probe\FusionTests.exe
python -I -B tools/run_fusion_probes.py probe --mode stress
~~~


推荐为不同工作副本指定独立的 MACDOCK_BUILD_CACHE 路径。内部验证版本含离线探针，发布打包使用关闭该选项的新构建目录。

### 附加回归检查

安装 Python 3.9 或更新版本后，CMake 会加入设置搜索目录和版本字段检查。本次的打包和核验在 Windows x64 上完成。在生成安装包后可独立运行以下检查。

~~~powershell
python -X utf8 -I -B tests/SettingsCatalogTests.py
python -X utf8 -I -B tests/ReleaseGateTests.py build/release_stage/MacDock
~~~
