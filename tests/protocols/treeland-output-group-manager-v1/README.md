# 输出组、物理身份与布局通知

四个真实 headless 输出共用一条 C 客户端连接。客户端从独立的 `wl_output` 读取 UUID，
再用 `treeland_output_uuid_head_manager_v1` 识别对应的 wlr head。分组后镜像屏可以
失去独立的 `wl_output`，其 head 仍须返回原来的物理 UUID。

| 用例 | 客户端动作 | 预期证据 |
| --- | --- | --- |
| `group.first.add_output`、`group.second.add_output.two_groups_independent` | 先后给两组添加镜像 | 两组各自同坐标。合并位置时有新的 `position`，随后 `done` 携带新 serial。第二组加入时第一组的成员不变 |
| `group.second.swap_source.positions_and_uuid` | 只提交第二组的 `set_source` | `state` 中两头交换角色，原坐标与各自 UUID 保持。若 wlr 字段都未变，允许沿用上次快照 |
| `group.output_management.apply_state_consistent` | 仅为镜像请求位置 (40,60) | 收到一次成功，桌面位置和独立配置保持不变 |
| `group.output_management.disable_mirror` | 用 wlr 配置禁用镜像，再用原 power control 请求 ON | 镜像从有效组移除，head 仍可查询 UUID，电源报告 OFF，ON 无法撤销用户禁用。生产头的 active 和 enabled 均为假 |
| `group.output_management.reenable_mirror`、`group.dissolve.first` | 以 1600×900、缩放 1.25 重新启用原镜像，再解组 | 配置成功一次，重新入组和解组后物理输出都保持新模式和缩放 |

前两行只用分组请求、事件循环同步和身份查询，不追加配置 apply。客户端按接收顺序打印组状态、
位置和 `done(serial)`。组对象的 `done` 只标记初始化完成，与 wlr 批次结束事件分开。
其他用例覆盖占用冲突、无效 UUID、成员移除、临时晋升及解散后的错误。
fixture 提供帧驱动、可用性变化和内部状态回读。真实面板画面一致性与跨进程持久化仍需另验。
