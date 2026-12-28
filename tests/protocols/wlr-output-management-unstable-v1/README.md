# `wlr-output-management-unstable-v1` 测试规范

## 范围

- XML / interface：`dde-wlroots/protocol/wlr-output-management-unstable-v1.xml` /
  `zwlr_output_manager_v1`、head、mode、configuration 与 configuration-head v4。
- 测试源码：`tests/protocols/wlr-output-management-unstable-v1/`。
- Fixture：完整 Treeland desktop integration fixture 与一个 `1920×1080` headless output。
- 覆盖等级：**P / E**；P 覆盖 native global 的快照、transaction 与生命周期，E 覆盖配置从
  client 经 `WOutputManagerV1`/`WaylandServer` 提交到真实 output 的 position、transform 与 scale。

## 必须观察到的结果

| XML 语义 | 客户端动作 | 必须观察到的结果 | 证据层级 |
| --- | --- | --- | --- |
| 初始 output 描述 | bind manager v4 并 roundtrip | 一个 head、`name`、`description`、virtual mode 的 `size`、`current_mode`、`enabled`、`position`、`transform`、`scale`、`adaptive_sync` 与携带 serial 的 `done`；仅在固定刷新率时要求 `refresh` | P |
| enabled configuration test | 用最新 serial 创建 configuration，为唯一 head 调用 `enable_head`、custom mode、position、transform、scale、adaptive-sync 后 `test` | 唯一 `succeeded`，无 `failed/cancelled`；不改变 output 状态 | P |
| disabled configuration test | 新 configuration 对唯一 head 调用 `disable_head` 后 `test` | 唯一 `succeeded`，不关闭 fixture output | P |
| apply 的业务结果 | enabled configuration 设置 custom `1920×1080`、position `(37,53)`、`transform=90°`、`scale=2` 后 `apply` | `succeeded`，fixture 从真实 production output 读取到 enabled、单屏投影坐标 `(0,0)`、90° 与 scale 2 | E |
| 恢复配置 | 用新 serial apply `(0,0)`、normal transform、scale 1 | `succeeded`，真实 output 回到 `(0,0)`、normal、scale 1 | E |
| manager/head/mode 生命周期 | `stop`、收到 `finished`，release head 与虚拟 mode | `finished` 恰好一次，client 可释放子资源 | P |
| 多输出 only-test | 多输出场景对 A request 设置 scale/position 后仅 `test` | 唯一 `succeeded`，真实 head 状态与 helper pending state 不变 | I |
| 重复禁用 | B 已禁用，先单独 disable B，再同时配置 A 并 disable B | 首次无需渲染即成功，第二次仅渲染 A 后成功，各收到一次 succeeded；B 保持禁用、无待提交状态，随后可重新启用 | E / P |
| 同步启用完成 | fixture 禁用并移出 B 的 layout，request 启用 B 后只 roundtrip、不调用 render | 请求内同步 render 完成唯一 `succeeded`，B 回到 enabled/active/layout | E |
| 完整多头请求 | 三个 head 同时修改 scale 后 apply，fixture 渲染全部 head | 唯一 `succeeded`，三个 scale 生效、桌面保持三个活跃布局 | E |
| 部分请求 | 配置只包含 A 并修改 scale | `succeeded` 后仅 A 变化，B/C 的 scale 与几何完全不变 | E |
| 会话中断 | A 已提交、B/C 尚未提交时切到第二账户，再切回 A 并发新请求 | 旧请求只发一次 `failed`，已提交的 A 恢复，状态等于请求前；新请求仍可 `succeeded`（旧 helper 回调不完成新请求） | E / P |
| 部分失败与拔出 | A 渲染成功，B 的呈现 helper 在提交前失效，C 同时 unplug；随后 apply A/B 新配置 | 旧请求只发一次 `failed`；客户端未收到 A 的中间 scale，A 恢复、B 保持原状态、C 消失；两个存活桌面仍在 layout，primary 可用；新请求 `succeeded` | E / P |
| 原屏拔出 | 仅 A 启用，申请启用 B、禁用 A，B 同步提交后拔出 A | 只收到一次 `failed`，B 保持启用、进入布局并成为主屏 | E / P |

## 生产结果

wlroots 原生实现 `wlr_output_manager_v1`；waylib 的 `WOutputManagerV1` 创建并拥有 native
manager。`WaylandServer::init()` 通过 `m_server->attach<WOutputManagerV1>()` 发布 global，并把
`requestTestOrApply` 接到 `WaylandServer::onOutputTestOrApply()`。

测试不会在 fixture 伪造 configuration result。`test` 由 WaylandServer 对真实 output 调用
`wlr_output_test_state()` 后回传 `succeeded`；`apply` 则进入 production render/commit job，完成后
由 `WaylandServer::onOutputCommitFinished()` 发送 `succeeded`、更新 output layout。fixture 随后读取
`RootSurfaceContainer` 中同一个 `WOutput` 的 `WOutputItem`，并读取该 output 的 production
orientation/scale。因此单屏请求 `(37,53)` 后的投影 `(0,0)`、90°、scale 2 及回滚 `(0,0)`、normal、scale 1 是 E 级输出布局
结果，而不仅是 client 收到了成功 event。

### E 级覆盖流程

1. fixture 在 CI 的 `WLR_BACKENDS=headless;WLR_RENDERER=pixman` 环境创建一个真实
   `1920×1080` headless `wlr_output`，不依赖物理显示器、GPU 或系统 display manager；
2. client 以 manager `done` 的最新 serial 创建完整 configuration，提交 custom mode、position
   `(37,53)`、90° transform 和 scale 2；
3. production `WOutputManagerV1` 发出 apply signal，`WaylandServer` 对真实 output 建立 commit job；成功
   回调更新 output layout 并发送 configuration `succeeded`；
4. client 在成功 event 后调用 fixture，fixture 从同一个 production `WOutputItem` 读取位置，并从
   同一个 `WOutput` 读取 orientation 和 scale，必须分别为 `(0,0)`、90°、2；
5. client 用新 serial apply normal、scale 1、`(0,0)`，并以相同的 production state readback
   验证恢复。

步骤 4 与 5 不读取 client event 缓存，也不调用测试专用 setter；因此该结论是 E 级。该流程待首次
CI 执行记录结果，当前未因本次实现而声称已通过。

## 已知边界 / 下一项结果

- 事务用例中的 B 失败通过 fixture 在提交前重建其呈现（旧 `WOutputHelper` 销毁，排队任务按失败计数）触发；
  headless fixture 没有真实驱动级 commit 失败注入能力，也没有映射窗口来断言 placement 抑制释放后的窗口位置，
  这两项保留为未覆盖边界。
- headless output 没有固定 mode；测试以生产 headless 的 custom `1920×1080` mode 覆盖
  `set_custom_mode`。有固定 mode 的 GPU/X11 runner 可补 `mode/size/refresh/preferred/current_mode` event
  与 `set_mode` 的 I/E 路径。
- 尚未构造 stale serial 的 `cancelled`，以及 duplicate/unconfigured/used configuration 的 error；这些
  应由独立连接断言 protocol error，避免破坏主 E 链路。
- 尚未验证多 output 的相对布局、成功禁用的 apply、adaptive-sync 的硬件结果，或 output hotplug
  导致的 mode `finished`。这些场景需要多 head 或支持 VRR 的 runner；scale/transform 已覆盖
  production state，不等同于最终像素 readback。
