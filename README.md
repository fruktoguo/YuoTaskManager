# YuoTaskManager

面向 Windows 11 x64 的原生 C++20 现代任务管理器与系统工具箱。单文件零第三方运行时依赖，融合 60–240Hz 物理弹簧 Fluent 动效、高刷抗锯齿性能图表、进程一键防火墙断网、内置现代注册表编辑器，以及一键安装与 `Ctrl+Shift+Esc` 无损接管能力。

## 核心特性

- **进程与详细信息管理**：
  - 按应用、后台进程、Windows 进程自动分组，支持父子进程树展开、实时热力图平滑渐变、全字段搜索（名称/发布者/PID/路径/用户）。
  - 完整进程控制：切换/最小化/最大化/还原窗口、结束任务/进程树（核验 PID + 创建时间防重用误杀）、效率模式、优先级、处理器相关性、等待链分析、重启资源管理器（Restart Manager）。
  - **进程一键禁止联网 / 恢复联网**：在进程列表**右键「网络」格**（或进程任意行）即可通过 Windows Defender 防火墙创建入/出站阻止规则，并主动切断已有活跃 TCP 连接，被禁网程序在网络列高亮显示红色「已禁网」，支持在「已禁网程序管理」中统一恢复。
- **实时性能监控**：
  - CPU（支持总利用率 / 逻辑处理器多核视图 / 内核时间叠加）、内存（含圆角渐变内存组成条）、物理磁盘、活动网卡、硬件 GPU 的 60 秒实时抗锯齿渐变曲线。
  - 新采样到来时如示波器般平滑向左推进，支持左右分栏 1:1 拖拽、图形摘要视图与设备切换。
- **内置注册表编辑器 (`Ctrl+8`)**：
  - 支持地址栏路径直达（兼容 `HKCU`/`HKLM` 缩写与完整路径）、常用系统路径书签、树形惰性展开、左右分栏与列宽精准拖拽、顶部搜索框实时过滤键值。
  - 支持新建/重命名/删除子项与各类数值（`REG_SZ`、`REG_EXPAND_SZ`、`REG_DWORD`、`REG_QWORD`、`REG_MULTI_SZ`、`REG_BINARY`，支持十六进制/十进制实时换算）、导出标准 UTF-16LE `.reg` 备份、一键在系统 `regedit` 中定位，以及从「启动应用」页面直接跳转至对应 `Run` 键。
- **应用历史记录 · 启动应用 · 用户 · 服务**：
  - 内存级会话资源统计、启动项启禁用、本地会话断开/注销、本机 SCM 服务启停暂停重启与联动跳转。
- **高刷 Fluent 动效与零误差分栏拖拽**：
  - 基于解析物理弹簧 + 32-bit DIB 亚像素 SDF 抗锯齿渲染管线 + `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` 自适应刷新率驱动（60–240Hz），静止时自动停表保持 0% 空闲 CPU。
  - 表格列宽、性能页左右分栏、注册表分栏均支持 1:1 像素级精准跟手拖拽（支持高 DPI 与横向滚动冻结）。
- **快速安装 · 自启 · 替换 `Ctrl+Shift+Esc` · 全选项自动保存**：
  - 一键快速安装至 `%LOCALAPPDATA%\Programs\YuoTaskManager\`（创建开始菜单快捷方式与 Windows「已安装的应用」卸载入口，免管理员权限）。
  - 支持开机静默自启常驻托盘 + 单实例秒唤起。
  - 支持通过 Windows 官方 `Image File Execution Options\taskmgr.exe` (`Debugger`) 机制替换 `Ctrl+Shift+Esc`、任务栏右键与 `Ctrl+Alt+Del` 任务管理器入口（不修改 `System32\Taskmgr.exe` 原文件，随时一键无损还原；菜单「打开系统任务管理器」仍可临时放行打开原版）。
  - **所有视图与偏好即时自动持久化**至 `HKCU\Software\YuoTaskManager`（含性能页多核/内核时间/摘要/分栏/设备选择、注册表路径/分栏、各页列宽与排序、主题/刷新速率等），重启不丢失。

## 常用快捷键

- `Ctrl+F` / `F3`：聚焦顶部搜索框（支持进程/服务/注册表数值实时筛选）
- `Esc`：清空搜索、退出图形摘要或取消拖拽
- `Ctrl+1` ~ `Ctrl+9` / `Alt+1` ~ `Alt+9`：切换页面
- `Ctrl+Tab` / `Ctrl+Shift+Tab`：前后切页
- `Ctrl+N`：运行新任务
- `F5`：立即刷新
- `Ctrl+C`：复制当前行、设备指标或注册表键路径/数值
- `Delete`：结束任务 / 删除选中注册表项或数值
- `Alt+Enter`：文件属性
- 按住 `Ctrl`：临时固定列表排序方便点击；`Shift+滚轮`：横向平滑滚动

## 命令行参数

- `--install`：快速安装并启动安装版
- `--install-quiet`：静默安装/覆盖更新并开启自启
- `--uninstall`：启动交互式完整卸载并还原系统默认任务管理器
- `--autostart`：静默启动至系统托盘
- `--self-test`：运行完整自动化自测（只读，不修改用户真实设置与系统规则）

## 构建与自测

环境要求：Windows 11 x64 + Visual Studio 2022（「使用 C++ 的桌面开发」、MSVC v143、Windows 11 SDK）。零外部第三方依赖。

```powershell
# 编译 Release 并运行完整自测
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release -Test

# 编译 Release、自测并直接静默安装/更新到本机
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release -Test -Install

# 编译 Debug 并运行完整自测
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Debug -Test
```

## 开源许可

本项目采用 [MIT License](LICENSE) 开源。
