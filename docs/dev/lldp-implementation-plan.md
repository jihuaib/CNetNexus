# LLDP 实现说明

本文档记录当前 LLDP 实现状态和设计边界。原始分阶段计划已经落地，历史进度见 `docs/dev/lldp-progress.md`。

## 当前实现

LLDP 已作为独立模块实现：

```text
include/lldp.h
src/lldp/
  lldp_proc.c
  lldp_main.c
  lldp_cli.c
  lldp_db.c
  lldp_bdr.c
  db/
  work/
  resources/module.conf
  resources/commands.xml
```

公共集成点：

- 模块 ID：`14`
- IPC 端口：`4014`
- IPC 类别：`0x000E`
- supervisor 通过 `src/lldp/resources/module.conf` 发现模块。
- CLI 通过 `src/lldp/resources/commands.xml` 加载命令。
- 构建产物为 `netnexus-lldp`。

## 协议范围

当前实现覆盖标准 LLDP 邻居发现：

- 发送目的 MAC 为 `01:80:c2:00:00:0e`。接收也支持末字节为 `03` 或 `00` 的 LLDP 组播以及一至两层 VLAN 标签。
- Ethertype：`0x88cc`
- TLV 头部：2 字节，高 7 位为类型，低 9 位为长度
- TX/RX 通过 worker 内的 `AF_PACKET` raw socket 完成
- 邻居 key：`ifname + chassis_id + port_id`
- TTL 0 立即删除邻居
- 定时器周期清理过期邻居

已处理 TLV：

- Chassis ID
- Port ID
- TTL
- 端口描述
- 系统名称
- 系统描述
- 系统能力
- 管理地址
- End of LLDPDU
- NVIDIA 组织专用 TLV（类型 127，OUI `48:b0:2d`，子类型 0、1、2）

其他组织和未知子类型按普通未知 TLV 跳过。标准邻居信息通过 LLDP-MIB 上报。

## NVIDIA 不可达前缀

接收行为与 [NetNexus 的 LLDP 说明](https://github.com/jihuaib/NetNexus/blob/master/docs/LLDP.md) 对齐。扩展只影响 LLDP 运行态，不参与选路或报文发送。

- `lldp_packet.c` 校验 PDU 类型、IPv4/IPv6 地址和掩码并归零主机位。前缀缺少有效 PDU 类型、同一 CIDR 的 W 标志冲突或前缀 TLV 损坏时拒收整帧，避免把无效通告当作清空操作。
- `lldp_worker.c` 按本地接口和机箱、端口标识的原始字节及子类型识别邻居。每个接口最多保留 256 个邻居，超限时先移除最久没有刷新的邻居。有效的普通通告继续刷新 TTL。重组和老化优先使用内核收包时间。
- `lldp_prefix.c` 按邻居重组至多 5 帧，合并重复条目，在完整更新通过一致性和容量检查后提交。即时更新只处理变更项，周期更新核对所含地址族。全局表按完整 CIDR 计数，最后一个来源撤销时删除，全局上限为 4096 个不同前缀。
- `lldp_prefix_show.c` 按邻居编号展示生效表。查询和导出均保留不同邻居通告的相同前缀及同一地址的不同掩码。`Unreachable prefixes` 和 `Matched` 按邻居累加，协议概览、统计和全局历史按完整 CIDR 去重。
- 最近完整更新独立于最近 32 条处理记录。历史保存每帧的原始字节、本邻居和全局增删，滚动淘汰不影响生效表。

## 配置模型

持久化表：

```text
lldp_protocol
lldp_interface
```

运行时邻居表只保存在 worker 内存中，不写入 DB。

全局 `lldp` admin-up 后，IF cache 中符合条件的物理以太接口会成为 LLDP 候选接口。接口隐式默认是 enable；
`no lldp enable` 是持久化的 negative override，`lldp enable` 则恢复隐式默认并删除该 override。

## CLI

全局配置：

```text
lldp
no lldp
lldp timer <5-32768>
no lldp timer
lldp hold-multiplier <2-10>
no lldp hold-multiplier
```

接口配置：

```text
lldp enable
no lldp enable
lldp admin-status txrx|rxonly|txonly|disabled
no lldp admin-status
lldp port-description <text>
no lldp port-description
```

展示命令：

```text
show lldp
show lldp interface
show lldp neighbors
show lldp neighbors detail
show lldp statistics
show lldp unreachable [neighbor <id>] [ipv4 | ipv6] [<ip> [<prefix-length>]] [export]
show lldp unreachable [neighbor <id>] history [<sequence>]
show lldp unreachable [neighbor <id>] last-update
clear lldp neighbors
```

查询不可达前缀时，单个 IP 匹配所有覆盖该地址的网段。用空格追加前缀长度后，先归零主机位，再精确匹配网段和掩码长度。输入不接受斜杠写法。示例见 [LLDP CLI 文档](../cli/lldp.md#查询生效前缀)。

## 工作线程设计

worker 当前负责：

- epoll 事件循环
- command eventfd
- 1-second timerfd
- 非阻塞 `AF_PACKET` raw socket
- TX 周期调度
- RX 报文解析
- 邻居更新、删除和老化
- 统计计数器

TX 条件：

- 全局 LLDP admin-up
- 接口启用并 link-up
- 接口存在有效 ifindex
- admin-status 允许 TX

RX 条件：

- 收到 EtherType `0x88cc`
- 忽略 `PACKET_OUTGOING`
- `sll_ifindex` 能映射到 IF cache 中的逻辑接口
- 全局和接口启用，链路已连接且 admin-status 允许 RX

模块关闭时会 best-effort 发送 TTL 0 LLDPDU。

## 运行要求

LLDP raw socket 需要 `CAP_NET_RAW`。本地 CMake post-build 会尝试对 `netnexus-lldp` 设置能力；容器/GNS3 环境需要相应 capability。

Docker/GNS3 运行建议：

```text
--cap-add NET_ADMIN --cap-add NET_RAW
```

## 验证

单元测试覆盖报文边界、分片、超时、共享前缀撤销、历史滚动和超容量回滚，无需原始套接字权限。

```bash
cmake -S . -B build-lldp -DBUILD_TESTING=ON
cmake --build build-lldp --target lldp_packet_test lldp_prefix_test
ctest --test-dir build-lldp -R '^lldp_' --output-on-failure
```

双节点拓扑测试从对端注入扩展帧，核对 CLI、TTL 老化和接口清理。

```text
scripts/ci/modules/lldp/n2-l1-g1/top.yaml
scripts/ci/modules/lldp/n2-l1-g1/lldp_basic.py
scripts/ci/modules/lldp/n2-l1-g1/lldp_unreachable.py
```

运行方式：

```bash
./scripts/dev/build-docker-image.sh --docker-image netnexus-ci:localtest
python3 scripts/ci/module_runner.py \
  --image netnexus-ci:localtest \
  --modules-dir scripts/ci/modules/lldp/n2-l1-g1 \
  --report-dir scripts/ci/reports/lldp
```

## 已知边界

- 暂不解释 LLDP-MED、DCBX 或其他组织扩展。
- 不提供 per-TLV enable knob。
- 不持久化邻居、前缀或接收历史。
- worker command path 仍以当前模块内部同步分发为主，未抽象成通用队列框架。
