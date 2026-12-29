# `wlr-output-power-management-unstable-v1` 测试规范

## 范围

- XML / interface：`dde-wlroots/protocol/wlr-output-power-management-unstable-v1.xml` /
  `zwlr_output_power_manager_v1` 与 `zwlr_output_power_v1` v1。
- 测试源码：`tests/protocols/wlr-output-power-management-unstable-v1/`。
- Fixture：完整 Treeland desktop integration fixture 与启动时已有的真实 headless output。
- 覆盖等级：**P / E**；P 覆盖 native resource、排他约束、生命周期与 error，E 覆盖 OFF/ON
  经生产 `WaylandServer` 提交到真实 output enabled state。

## 必须观察到的结果

| XML 语义 | 客户端动作 | 必须观察到的结果 | 证据层级 |
| --- | --- | --- | --- |
| 初始状态 | 为真实 `wl_output` 调用 `get_output_power` 并 roundtrip | 恰好一次 `mode(on)`，无 `failed` | P |
| 每 output 排他 control | 在第一个 control 有效时再次 `get_output_power` | 第二对象只收到一次 `failed`，没有 `mode` | P |
| manager/child 生命周期分离 | destroy manager 后继续使用第一个 power object | 子对象仍有效；不产生 protocol error | P |
| 关闭 output 的业务结果 | 第一个 object 在 manager destroy 后 `set_mode(off)` | 收到 `mode(off)`；fixture 从真实 production `WOutput` 读取 `enabled=false`，同时读取 `active=true`、仍在 layout 中、desktop output 数量不变 | E |
| 恢复 output 的业务结果 | 对同一 object 调用 `set_mode(on)` | 收到 `mode(on)`；同一 production `WOutput` 读取 `enabled=true`，`active` 与 layout 成员关系不变 | E |
| power object 生命周期 | destroy power object 与 `wl_output` | 正常释放，无 use-after-free 或 protocol error | P |
| 非法 mode | 独立连接中发送 `set_mode(2)` | display 因 `zwlr_output_power_v1.error.invalid_mode` 断开 | P |

## 生产结果

OutputManager::setPowerMode 调用 OutputHead::setPower。客户端在销毁 manager 后保留 control，
依次请求 OFF 和 ON。每步都检查 mode 事件和 WOutput::isEnabled()，并确认 active 始终为真、
输出始终在布局内。最后 fixture 拔出唯一的 headless 输出，客户端应只收到一次 failed，
没有额外的 mode，生产输出数归零。非法模式在独立连接中核对错误接口和错误码。

[分组客户端](../treeland-output-group-manager-v1/README.md) 在真实 wlr 配置禁用镜像后，
用原 control 发送 ON，验证用户禁用的屏幕不会被电源请求唤醒。

## 已知边界 / 下一项结果

- headless backend 能证明 enable state commit，但不能证明物理面板实际进入 DPMS/省电状态；该结论需
  DRM/KMS runner、可观测 connector power state 或外部功耗/屏幕 readback 证据。
- 没有生产 trusted-client/authorization hook；任何可连接 client 均可取得 control。测试只记录 native
  wlroots 的排他约束，不将其误报为授权策略。
