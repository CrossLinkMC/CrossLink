# CrossLink

面向 Minecraft Bedrock 的可扩展转发网关。玩家只连接网关，由网关维护到大厅和子服的连接；配合 CrossLinkTransfer 与 LinkBackend，可在不重新连接网关的情况下切换后端服务器。

当前目标是 **Windows x64 / Bedrock 1.26.60 / 协议 2225**。这是早期预览版，不是已完成生产验证的稳定代理。

## 项目组成

```text
Bedrock 客户端
    │ NetherNet
    ▼
CrossLink（独立网关）
    ├─ CrossLinkTransfer（网关 DLL 插件）
    ├─ NetherNet ── 大厅 BDS + LeviLamina + LinkBackend
    └─ NetherNet ── 子服 BDS + LeviLamina + LinkBackend
          控制面：LinkBackend → 网关 TCP / JSON Lines
```

| 仓库 / 文件 | 职责 |
| --- | --- |
| [CrossLink](https://github.com/CrossLinkMC/CrossLink) / `crosslink.exe`、`crosslink_core.dll` | NetherNet、编解码、会话、路由、控制通道和插件宿主 |
| [CrossLinkTransfer](https://github.com/CrossLinkMC/CrossLinkTransfer) / `CrossLinkTransfer.dll` | 预热登录、切服事务、实体清理、模式及维度状态衔接 |
| [LinkBackend](https://github.com/CrossLinkMC/LinkBackend) / `LinkBackend.dll` | BDS 侧身份绑定、保存释放、加载完成确认与跨服命令 |

源码目录：`include/` 是公共 API，`src/` 是核心实现，`launcher/` 是启动入口，`config/` 是配置模板，`third_party/` 是预生成协议代码，`docs/` 是架构与更新记录。

## 项目完成度

- 已实现：NetherNet 前后端连接、压缩与握手处理、登录重签、插件加载、常驻控制通道和后端切换。
- 已实测核心场景：进服、大厅与子服往返、背包及交互、创造/生存界面同步、子服下界切换、下界返回大厅主世界，以及退出清理。
- 已进行包级回归：模式通知与默认模式、玩家 ID 映射、加载 ID 配对、跨服维度确认隔离、区块请求维度等。
- 尚未完成：LAN 自动发现（UDP 7551）、Xbox Live/好友信令、广泛版本兼容和大规模压力测试。
- 仍需验证：多人高并发、复杂模组、不同资源包组合、公网/NAT 环境和异常恢复。源服释放后的失败会断开玩家，不保证无损回滚。

已实测环境为 BDS **1.26.60.6 + LeviLamina 26.60.9**；预生成编解码来自同协议的 1.26.60.30。不要据此假定所有 1.26.60 发行版本都兼容。

## 使用方法

### 1. 下载并放置文件

三个组件的组合预发布包仅在本仓库的 [Releases](https://github.com/CrossLinkMC/CrossLink/releases) 发布，ZIP 中恰有三个 DLL，分置三个目录：

```text
CrossLink/          crosslink.exe、crosslink_core.dll、config/、docs/、licenses/
CrossLinkTransfer/  CrossLinkTransfer.dll、manifest.json、配置模板、docs/
LinkBackend/        LinkBackend.dll、manifest.json、配置模板、docs/
```

1. 将 `CrossLink/` 作为网关工作目录。
2. 将完整的 `CrossLinkTransfer/` 复制到 `CrossLink/plugins/CrossLinkTransfer/`。
3. 在大厅和每个子服安装匹配版本的 BDS 与 LeviLamina，把完整的 `LinkBackend/` 复制到各自的 `mods/LinkBackend/`。
4. 本包不包含 BDS、LeviLamina、世界存档或 VC++ 运行库；请自行安装。Windows 需要 Visual C++ x64 运行库。

### 2. 配置网关与后端

在网关目录打开 PowerShell：

```powershell
Copy-Item config/crosslink.example.json config/crosslink.json
```

编辑 `config/crosslink.json`：

- `servers`：填写真实的后端 ID、地址和 **TCP 信令端口**；`entryServer` / `lobby` 指向大厅 ID。
- `control.token`：改为至少 32 字符的随机令牌，所有 LinkBackend 使用同一个值。
- `network.listenPort`：客户端连接的网关 TCP 信令端口，默认 19132。
- `nethernet.icePortBegin/icePortEnd`：网关 ICE 使用的 UDP 端口范围，防火墙也要放行。
- `pluginDir`：默认 `plugins`。首次运行会生成插件配置。

为每个 BDS 设置：

```properties
transport=nethernet
online-mode=false
client-side-chunk-generation-enabled=false
```

同机运行多个 BDS 时，**TCP 信令端口和 UDP 媒体端口不能互相占用**。例如：

| 实例 | TCP `server-port` | UDP `server-udp-ports` |
| --- | --- | --- |
| 大厅 | 19133 | 19134 |
| 子服 | 19135 | 19136 |

将 `LinkBackend/config/config.example.json` 复制为 `config/config.json`，分别填写 `serverId`、网关控制地址与相同令牌；`serverId` 必须与网关 `servers[].id` 完全一致。

### 3. 启动与跨服

从网关根目录启动，再启动大厅和子服：

```powershell
.\crosslink.exe --config config/crosslink.json
```

客户端通过“添加服务器”直连网关地址。OP 或服务器控制台执行：

```text
cltransfer <玩家选择器> <服务器标签>
cltransfer @s survival
cltransfer @a lobby
```

标签来自网关拓扑并排除当前服；控制台没有自身玩家，使用 `@a` 或玩家名。跨服默认要求目标 LinkBackend 在线。

### 安全与限制

- 后端采用离线登录与网关身份传递，**只允许网关访问后端游戏端口**；不要将后端直接暴露给公网，也不要将这套链路宣称为完整 Xbox 身份验证。
- 控制通道默认绑定回环地址，令牌鉴权不等于 TLS。跨机器部署请使用可信内网/VPN并限制防火墙。
- 不要公开真实配置、令牌、TLS 私钥或 `nethernet-identity.pem`。身份私钥首次启动时生成，应妥善保存。
- 切服不是跨服背包/经济/世界数据同步系统，各服仍管理各自数据。资源包不一致、协议版本不同的组合不保证可用。
- 升级前停止进程并备份配置和世界；不要在正式服务器上直接覆盖测试。

## 自行编译

需要 Git、xmake 3.x、Windows x64 C++ 工具链、Windows SDK、C++23 标准库支持。当前构建环境使用 VS 2026；**LinkBackend 必须使用 clang-cl**，不要让 MSYS2 的 GCC/头文件污染构建 PATH。

三个仓库并排克隆，然后依次构建：

```powershell
git clone https://github.com/CrossLinkMC/CrossLink.git
git clone https://github.com/CrossLinkMC/CrossLinkTransfer.git
git clone https://github.com/CrossLinkMC/LinkBackend.git

Set-Location CrossLink
xmake f -p windows -a x64 -m release -y --build_plugins=n --build_tests=n
xmake -y

Set-Location ../CrossLinkTransfer
xmake f -p windows -a x64 -m release -y --crosslink_dir=../CrossLink
xmake -y

Set-Location ../LinkBackend
xmake f -p windows -a x64 -m release -y --toolchain=clang-cl
xmake -y
```

产物位于各仓库的 `build/windows/x64/release/`；网关另复制到 `bin/`，传送插件自动安装到网关 `plugins/`，LinkBackend 打包到 `bin/LinkBackend/`。首次构建由 xmake 下载依赖。

协议代码已预生成，正常构建不需要 Python 或子模块。修改协议版本必须同时更新编解码，不能仅改版本数字。Release 模式生成的 PDB 是符号文件，不代表 Debug 构建。

## 依赖、代码来源与贡献

主要依赖包括 bedrock-protocol、libdatachannel/libjuice/usrsctp、OpenSSL、zlib、Snappy、fmt、magic_enum、nlohmann_json；BDS 侧使用 LeviLamina、levibuildscript 和其依赖。详情与许可证见 [第三方声明](docs/THIRD_PARTY.md)，协议来源见 [VENDOR.md](third_party/bedrock-protocol/VENDOR.md)。

感谢 EndstoneMC 的协议代码、LeviMC/LiteLDev 的加载器与模板，以及项目作者的 [meshgate](https://github.com/xianyubb/meshgate) / [meshgate-agent](https://github.com/xianyubb/meshgate-agent) 前期实现。网关插件模型参照 LeviLamina，NetherNet 调研参考 Mojang、CloudburstMC 与 WaterdogPE 的公开资料；参考资料不等于整体代码合并或相同许可证。

欢迎提交 Issue / PR。请附 BDS、LeviLamina 与客户端版本、复现步骤和脱敏日志；涉及协议或状态机的改动请提供回归证据。请勿提交密钥、令牌、服务器存档或未经许可的第三方代码。

更多内容：[架构说明](docs/ARCHITECTURE.md) · [更新日志](docs/CHANGELOG.md)。
