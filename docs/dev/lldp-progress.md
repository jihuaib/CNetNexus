# LLDP 进度

LLDP 已从实现计划推进到可构建、可配置、可通过 raw socket 收发的独立模块。当前状态说明见 `docs/dev/lldp-implementation-plan.md`，用户 CLI 见 `docs/cli/lldp.md`。

## 已完成

- 公共集成：
  - `include/dev.h`
  - `include/lldp.h`
  - `src/CMakeLists.txt`
- 模块进程和生命周期：
  - `src/lldp/lldp_proc.c`
  - `src/lldp/lldp_main.c`
  - `src/lldp/resources/module.conf`
  - build target `netnexus-lldp`
- DB/BDR/CLI：
  - `lldp_protocol`
  - `lldp_interface`
  - `lldp`, `no lldp`
  - 全局 timer/hold 命令
  - 接口 enable/admin-status/port-description 命令
  - current-configuration 输出
- 报文编解码：
  - 构建 LLDPDU
  - 解析 LLDPDU
  - 必选 TLV 校验
  - 有界字符串拷贝
  - 解析 NVIDIA 不可达前缀扩展，跳过未知 TLV
- Worker：
  - epoll 循环
  - timerfd
  - command eventfd
  - 非阻塞 `AF_PACKET` raw socket
  - 周期 TX
  - RX 解析和更新
  - TTL 0 删除
  - 邻居老化和链路断开清理
  - 不可达前缀分片重组、即时更新、周期核对和全局引用计数
  - 关闭时 best-effort 发送 TTL 0
- 展示和统计：
  - `show lldp`
  - `show lldp interface`
  - `show lldp neighbors`
  - `show lldp neighbors detail`
  - `show lldp statistics`
  - `show lldp unreachable` 按邻居查询和导出，支持 IP 覆盖查询和指定前缀长度的精确查询
  - 最近完整更新和历史记录，跨邻居的相同前缀在明细中分别列出，在全局统计中按完整 CIDR 去重
  - `clear lldp neighbors` 仅清空 CLI 邻居列表
- CI 资源：
  - `scripts/ci/modules/lldp/n2-l1-g1/top.yaml`
  - `scripts/ci/modules/lldp/n2-l1-g1/lldp_basic.py`
  - `scripts/ci/modules/lldp/n2-l1-g1/lldp_unreachable.py`

## 验证方法

[LLDP 实现说明](lldp-implementation-plan.md#验证) 提供 CTest 和 Docker 拓扑测试命令。单测可以独立运行，拓扑测试需要容器具备原始套接字权限。

## 当前设计决策

- LLDP 保持为 `src/lldp/` 下的独立模块。
- LLDP 在 worker 中直接使用 raw `AF_PACKET` 以太网 socket。
- LLDP 依赖 IF cache 获取逻辑接口名、物理接口名、ifindex 和链路状态。
- 全局 `lldp` admin-up 默认启用符合条件的物理以太接口。
- 接口 `no lldp enable` 会作为显式关闭 override 持久化；`lldp enable` 恢复隐式默认并删除该 override。
- 邻居状态仅运行时保存，不持久化。
