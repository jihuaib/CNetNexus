# LLDP CLI 文档

LLDP 模块（module-id: 14）提供全局 LLDP 开关、全局 timer/hold 配置、接口 admin status、端口描述、邻居发现、不可达前缀查询和运行统计。

## 全局命令

| 命令 | 视图 | 说明 |
| --- | --- | --- |
| `lldp` | config | 启用 LLDP |
| `no lldp` | config | 关闭 LLDP |
| `lldp timer <value>` | config | 配置发送间隔，范围 5-32768 秒 |
| `no lldp timer` | config | 恢复默认发送间隔 |
| `lldp hold-multiplier <value>` | config | 配置 hold multiplier，范围 2-10 |
| `no lldp hold-multiplier` | config | 恢复默认 hold multiplier |

## 接口命令

| 命令 | 视图 | 说明 |
| --- | --- | --- |
| `lldp enable` | if, if-loop | 恢复接口隐式启用状态，并清除显式关闭 override |
| `no lldp enable` | if, if-loop | 在接口显式关闭 LLDP（持久化 negative override） |
| `lldp admin-status txrx` | if, if-loop | 接口收发 LLDP |
| `lldp admin-status rxonly` | if, if-loop | 接口仅接收 LLDP |
| `lldp admin-status txonly` | if, if-loop | 接口仅发送 LLDP |
| `lldp admin-status disabled` | if, if-loop | 接口禁用 LLDP 收发 |
| `no lldp admin-status` | if, if-loop | 恢复接口 admin status |
| `lldp port-description <text>` | if, if-loop | 配置端口描述 |
| `no lldp port-description` | if, if-loop | 删除端口描述 |

## 查看命令

| 命令 | 视图 | 说明 |
| --- | --- | --- |
| `show lldp` | global | 显示 LLDP 全局状态 |
| `show lldp interface` | global | 显示 LLDP 接口状态 |
| `show lldp neighbors` | global | 显示邻居概要，末两列为邻居编号 `ID` 和生效的不可达前缀数 `Unreachable` |
| `show lldp neighbors detail` | global | 查看邻居标识、剩余 TTL、不可达前缀数和待重组帧数 |
| `show lldp statistics` | global | 查看帧和邻居统计、全局不可达前缀数、更新生效、丢弃、超时和重置次数 |
| `clear lldp neighbors` | global | 清空 CLI 邻居列表，保留 TTL、不可达前缀和重组状态。收到下一次有效通告时重新显示该邻居 |

## NVIDIA LLDP 不可达前缀

启用全局 LLDP 后，处于 `rxonly` 或 `txrx` 的接口会自动接收 NVIDIA 组织专用 TLV（OUI `48:b0:2d`，子类型 0、1、2）。本机只查询和记录对端报告的不可达网段，不发送该扩展，也不修改路由表。以下示例将 GE-1 设为仅接收模式。

```text
config
lldp
if GE-1
lldp enable
lldp admin-status rxonly
end
show lldp neighbors
```

### 查询生效前缀

```text
show lldp unreachable [neighbor <id>] [ipv4 | ipv6] [<ip> [<prefix-length>]] [export]
```

默认按邻居编号分别列出前缀。同一网段由两个邻居通告时显示两次，`export` 也保留两行。地址相同但掩码长度不同的前缀分别显示。可从 `show lldp neighbors` 的 `ID` 列取得编号，用 `neighbor <id>` 只查该邻居。

输入完整 IP 可查到所有覆盖它的网段。精确查询时，在 IP 后用空格分隔前缀长度，IPv4 范围为 0–32，IPv6 为 0–128。命令行不接受斜杠写法。

| 命令示例 | 查询范围 |
| --- | --- |
| `show lldp unreachable` | 按邻居列出全部生效前缀 |
| `show lldp unreachable neighbor 3 ipv4 10.8.1.2` | 邻居 3 通告且覆盖该 IP 的所有前缀，例如 `10.0.0.0/8` 和 `10.8.0.0/16` |
| `show lldp unreachable 10.8.1.2 16` | 归零主机位，精确查找各邻居通告的 `10.8.0.0/16` |
| `show lldp unreachable ipv6 2001:db8::1 64` | 精确查找 `2001:db8::/64` |
| `show lldp unreachable ipv6 export` | 只输出所有邻居的 IPv6 CIDR，每行一条 |

`Unreachable prefixes` 是所查邻居的前缀总数，`Matched` 是各邻居匹配条数之和。`show lldp`、`show lldp statistics` 和全局历史的增删统计按完整 CIDR 去重。

`Pending frames` 表示已接收且仍待重组的帧数。`Waiting for a complete update` 表示尚未收到完整更新，收到完整的空更新后会直接显示 0 条。邻居离线后查询原编号会显示 `offline`，同一邻居在相关历史仍保留时重新上线会沿用原编号。

### 核对更新和清理原因

```text
show lldp unreachable [neighbor <id>] history [<sequence>]
show lldp unreachable [neighbor <id>] last-update
```

- `history` 从新到旧列出全局最近 32 条记录，指定邻居时仅显示其中属于该邻居的记录。处理结果包括 `pending`、`applied`、`discarded`、`timeout` 和 `reset`。
- 使用 `Seq` 列的序号查看详情，例如 `show lldp unreachable history 12`。详情包含 UTC 时间、接口、邻居标识、源 MAC、处理原因、本帧分片标志、逐条前缀和 W 标志。有对应报文时可在 `Raw HEX` 复制原始以太网帧。邻居自然老化或重组超时没有对应报文。
- `Added` 和 `Removed` 默认反映全局汇总的变化。用 `show lldp unreachable neighbor 3 history 12` 查看同一记录在邻居 3 上的变化。如果其他邻居仍通告该网段，邻居 3 的撤销不会计入全局删除数。
- `last-update` 显示在线邻居最近一次完整更新，包含各分片合并去重后的条目。即时更新只涉及部分前缀时，其条数可少于生效表。历史滚动不影响生效表和最近完整更新。

### 更新规则

| 收到的事件 | 处理方式 |
| --- | --- |
| 即时更新 | W=0 加入，W=1 撤销，重复条目只生效一次 |
| 周期更新 | 按本次涉及的地址族替换，未涉及的地址族继续保留 |
| 单帧空即时更新或完整空周期更新 | 清空该邻居两个地址族的前缀 |
| 分片 | S=1 开始，M=1 等待后续帧。最多 5 帧，收齐后一次生效。`rxonly` 重组超时为 30 秒，`txrx` 使用本地发送间隔 |
| 缺少首帧、类型不一致、W 冲突、格式错误、超时或超出容量 | 丢弃本次更新并保留原表。全局最多 4096 条去重后的生效前缀 |
| 普通 LLDP 通告 | 同一邻居的有效通告会刷新 TTL，无需携带 NVIDIA 扩展 |
| 接口邻居数达到 256 | 学习新邻居时移除该接口最久未刷新的邻居及其前缀 |
| TTL=0、TTL 到期、链路断开或关闭接收 | 清理受影响邻居的前缀、分片和最近完整更新。进程运行期间仍可查询历史 |

所有前缀及诊断记录仅保存在 LLDP 进程内存中。重启后需重新接收设备通告。

### 用抓包核对结果

可使用 NetNexus 的 [Wireshark 解析插件](https://github.com/jihuaib/NetNexus/blob/master/electron/resources/wireshark/netnexus-lldp-nvidia.lua) 和 [五帧示例抓包](https://github.com/jihuaib/NetNexus/blob/master/docs/public/captures/lldp-nvidia.pcap)。将插件放到 Wireshark 的 Personal Lua Plugins 目录并重启，用过滤器 `netnexus_lldp` 核对 PDU 类型、S、M 和 W。逐帧回放到已启用 LLDP 的空表时，生效前缀数依次为 3、2、2、3、0。第 3 帧是周期更新的首片，收到第 4 帧后才提交。
