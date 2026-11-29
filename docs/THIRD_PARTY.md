# 第三方依赖与代码来源

本清单区分实际编译依赖、开发工具与参考资料。CrossLink / CrossLinkTransfer 沿用原 README 的 MIT 许可声明，LinkBackend 保留其现有 CC0-1.0 模板许可证；没有将第三方代码重新许可为项目自身许可证。

## 本次 Windows x64 Release 使用的主要依赖

| 项目 | 版本 | 许可 | 用途 |
| --- | --- | --- | --- |
| EndstoneMC/bedrock-protocol | v0.4.6，ec394c9a437386448f60f33a7610ca3fb90fa089 | MIT | 预生成协议编解码，原声明见 third_party/bedrock-protocol/LICENSE |
| libdatachannel | v0.24.6 | MPL-2.0 | ICE/DTLS/SCTP/DCEP 与 WebRTC 数据通道 |
| libjuice | v1.7.4 | MPL-2.0 | ICE / UDP |
| usrsctp | 0.9.5.0 | BSD-3-Clause | SCTP |
| OpenSSL | 3.6.5 | Apache-2.0 | 加密与 TLS |
| zlib | 1.4 | zlib | 压缩 |
| Snappy | 1.2.2 | BSD-3-Clause | 压缩 |
| fmt | 12.2.1（网关）、11.2.0（后端构建依赖） | MIT，11.x 附可选例外 | 格式化 |
| magic_enum | v0.9.7 | MIT | 枚举名称 |
| nlohmann_json | v3.12.0 | MIT | JSON |
| plog | 1.1.11 | MIT | libdatachannel 日志依赖 |
| LeviLamina | 26.60.9 | LGPL-3.0 | 外部模组宿主与导入 API，不随组合包分发其 DLL |
| leveldb | 1.23 | BSD-3-Clause | 后端构建依赖 |
| SymbolProvider | v1.3.0 | 源文件 public-domain 声明 | 后端延迟符号解析辅助 |
| Boost.PFR | 2.1.1 | BSL-1.0 | LeviLamina 模板反射依赖 |

实际选项为 Windows x64、Release、MD 运行库；libdatachannel 禁用媒体和 WebSocket。依赖由 xmake / xrepo 安装，构建工具包括 CMake、levibuildscript、MSVC 与 clang-cl，不因工具被使用而自动包含其可执行文件。

## 二进制分发材料

原始许可证文本保存在本目录的 licenses/，组合包内随 CrossLink/docs/ 和 CrossLink/licenses/ 提供。

libdatachannel 与 libjuice 是文件级 copyleft 的 MPL-2.0。组合 ZIP 的 CrossLink/third_party_sources/ 附有本次使用的上游源码压缩包、xmake 构建配方和版本清单；配方保留 xmake 对 CMake 与包含头文件的构建调整。未复制 AGPL 网关实现。MPL 不会把项目自己的独立代码整体变成 MPL，但再分发者仍需保留声明并提供对应受覆盖源码。

上游源码与获取位置：

- https://github.com/EndstoneMC/bedrock-protocol
- https://github.com/paullouisageneau/libdatachannel
- https://github.com/paullouisageneau/libjuice
- https://github.com/sctplab/usrsctp
- https://github.com/openssl/openssl
- https://github.com/LiteLDev/LeviLamina
- https://github.com/xmake-io/xmake-repo

VC++ 运行库、Windows 系统 DLL、BDS 和 LeviLamina 需使用者自行安装。组合包不包含 Mojang 服务端、世界文件、LeviLamina DLL 或 Microsoft 运行库。

## 代码贡献与参考

- xianyubb / CrossLinkMC：项目实现、协议适配和切服状态管理。
- EndstoneMC：MIT 协议代码与二进制流实现；具体 vendored 提交见 third_party/bedrock-protocol/VENDOR.md。
- LeviMC / LiteLDev：LeviLamina、LinkBackend 起始模板，以及网关插件加载模型参考。
- 作者的 meshgate / meshgate-agent：前期切服、加载队列和控制面设计参考。
- Mojang bedrock-protocol-docs、CloudburstMC/Network、WaterdogPE：公开协议与架构资料参考；并非声明已将这些项目整体合并入源码。

提交第三方代码时应保留原版权头，注明来源、版本和许可。不要仅因为项目 README 写了 MIT，就删除任何依赖的声明。
