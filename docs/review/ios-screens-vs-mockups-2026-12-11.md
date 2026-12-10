# iOS 每屏对照设计稿（源码口径，2026-12-11）

CHIRP-UX-001 步骤三「每屏截图 vs mockup 对照」的 iOS 半边。android 半边已以模拟器实拍落地
（`mobile-shots-2026-12-05/`）；iOS 本机无 Swift/Xcode 工具链，macOS runner 也不起模拟器，
本轮**不产出截图**，改为逐屏读源码（`apps/ios/ChirpCompanion/Views/*.swift` + `App/Theme.swift`）
对照 `design/prototypes/mobile/` 10 屏稿与 `docs/ux/design-spec.md`。真机目验仍留用户（UI 闭项口径不变）。

## Token 基线

- `Theme.swift` 色值与 §2.1 逐一相同：bg `0f1115`、surface `161923`、surface2 `1c2030`、
  surface3 `232840`、border `2a3046`、borderSoft `222741`、text `f3f4f6`/`9ca3af`/`6b7280`、
  accent `6366f1`、accentStrong `4f46e5`、accentSoft `a5b4fc`、accentDim 14%、online `34d399`、
  danger `f87171`、warn `fbbf24`。
- 字阶 §2.2 齐备（display 21/700、title 17/700、body 15、secondary 13、caption 12、label 12/700、
  meta 11、chip 11/600）；圆角阶卡片 16 / 行与输入 12；头像 32/44/72。

## 逐屏对照

| 屏 | 稿图 | 视图 | 结论 | 注记 |
|---|---|---|---|---|
| 01 会话列表 | 01-sessions.png | SessionsView | 对齐 | 头像色相散列与 android `AvatarView` 逐字节同算；未读=accent 胶囊；新建群组入口在此 |
| 02 聊天窗 | 02-chat.png | ChatView | 对齐（气泡几何实证） | `UnevenRoundedRectangle` 18 / 尾角 6（mine 右下、theirs 左下）；输入坞 40pt 胶囊 + 40pt 圆形 accent 发送键；回应 chip 挂下缘 |
| 02b 群聊天窗 | — | ChatView | 对齐 | 他人消息带发送者行（meta 字阶） |
| 03 好友 | 03-friends.png / 03-friends-game.png | FriendsView | 对齐 | 好友/游戏好友分段；游戏在线状态三态 chip（未绑定/已开启/已关闭）；状态面不可用如实注记 |
| 04 通知中心 | 04-notifications.png | NotificationsView | 对齐 | 实时 feed；chip 语义按 kind（消息=game/好友=live/组队=warn/系统=neutral）；「服务端没有通知历史,登出即清」如实注记在说明节（NotificationsView.swift:136） |
| 05 我的 | 05-profile.png | ProfileView | 对齐 | 72 头像 + accent 环；ID 复制、设备、通知、词库、深色、关于、退出登录 |
| 06 登录 | 06-login.png | LoginView | 对齐 | 基址提示文案与 `HostConfig` 实际行为一致（五平面按固定端口派生） |
| 07 建群 | 07-group-create.png | SessionsView（alert） | **本轮修复** | 原只收群名；现必填「成员用户 ID」（群邀请制、无加好友 API，见 todo P1 平面路由缺口） |
| 08 组队/语音 | 08-party-voice.png | PartyVoiceView | 对齐 | 控制面在、媒体面如实不设计（§7） |
| 09 设备 | 09-devices.png | DevicesView | 对齐 | 推送注册态/顶号契约/游戏在线偏好 |
| 10 群设置 | 10-group-settings.png | GroupSettingsView | **本轮修复** | 原无群名入口；现只读群名段 + 说明（`chat.proto` 无改名 RPC，CreateGroup 不带 group_id，群名只创建时定） |

## 如实记录的未修项

1. ~~`ChipText.Tone` 含 `danger` 变体，§2.5 chip 语义表未定义~~ 已修（`dc3bb19a`）：无任何调用点使用，删除该变体，受限态（禁言/拒听）统一 warn；按钮面的 danger 变体（§2.5 danger-ghost）保留。
2. ~~气泡圆角 18/尾角 6 与 40pt 发送键为 ChatView 内硬编码值~~ 已修（`8e36b2b2`）：Theme 新增
   `radiusBubble`/`radiusBubbleTail`（与 Android `radius_bubble`/`radius_bubble_tail`、Harmony `R.bubble`/`R.bubbleTail` 同值）
   与 `sendButton`，`bubbleShape`/`inputRow` 改引用；引导竖线宽、引用块最大宽、内边距等间距值仍为硬编码（§2.3 未给竖线/间距 token）。
3. `Theme.surface3` 已定义但无视图引用——§2.1「开关未开」底色在 iOS 端暂无对应屏。iOS 端目前没有 `Toggle` 控件（android 的
   game-presence 开关、harmony 通知页开关在 iOS 都没有对应开关）；iOS 使用系统原生开关时无法改「关」态底色，要落地需要自绘开关，属设计裁决，未擅动（已记 todo 待裁决，`2612b518`）。
4. 截图口径缺口：本报告无实拍；用户真机目验时可按上表逐屏核对。

编译门禁：`.github/workflows/ios-app.yml`（run 48593699621 @ `8e55a5cf`：xcodegen + Simulator 构建 + `swift test`）。
