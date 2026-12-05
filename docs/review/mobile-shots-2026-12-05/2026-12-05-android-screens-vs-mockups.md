# android 每屏截图 vs mockup 对照（模拟器首轮，2026-12-05）

todo L324「每屏截图 vs mockup 对照」的模拟器半边。真机目验仍留用户（UI 闭项口径不变）。

## 口径

- 环境：headless emulator API 33（540×1170，swiftshader），`apps/desktop/dev/stack-up.sh` dev 栈
  （redis 6390 / app_auth 5300 scaffold / chirp_chat 5310 / app_gateway 5201 / party 7501 /
  voice 9001 / social 8001），APK=`assembleDebug` @ 修复后构建（含 `cc023bbc` 气泡 token 与
  本次会话时间崩溃修复）。
- 账号：`uxshotb`（发送侧）/`uxshota`（接收侧），scaffold 登录（用户 ID 即凭据）。
- 双向内容：DM 由模拟器 UI 发送；接收侧的实时来信用 host 侧 ws 探针（u32be 帧 + Packet +
  LoginRequest/SendMessageRequest 裸 protobuf，同 `scripts/demo_account.py` 手法）以
  `uxshotb` 身份发入 `ws://127.0.0.1:5201/`，模拟器在线窗口实时渲染。
- 稿图参照：`design/prototypes/mobile/shots/`（01–10，375×812 @2x 稿）。

## 逐屏对照

| 屏 | 稿图 | 实拍 | 结论 | 差异/注记 |
|---|---|---|---|---|
| 01 会话列表 | shots/01-sessions.png | app-01-sessions-sender.png / app-01-sessions-receiver.png | 结构一致 | 私聊分组行/头像字牌/预览/右侧时间对齐；未读 pill 见 app-04 头部 bell badge（本轮会话行无未读场景，接收侧行为实拍） |
| 02 聊天窗 | shots/02-chat.png | app-02-chat-mine-bubble.png / app-02-chat-both-bubbles.png | **§2.3 气泡几何实证一致** | 见下节；输入坞胶囊+圆形发送钮对齐 |
| 02b 群聊天窗 | — | app-02-chat-group-empty.png | 空态 | 群名+字牌头像头部；内容留待真实群聊 |
| 03 好友 | shots/03-friends.png | app-03-friends.png | 结构一致 | 好友/游戏好友分段+添加钮；列表空态（见发现 2：dev 栈拓扑下 social 平面经网关不可达，好友请求无法闭环） |
| 04 通知中心 | shots/04-notifications.png | app-04-notifications.png | 结构一致 | 今天分节+推送注册系统条目+全部已读钮+推送设置行；「服务端暂无历史」如实注记与稿一致 |
| 05 我的 | shots/05-profile.png | app-05-profile.png | 结构一致 | ID 行/复制/设备服务态/通知/词库/深色/关于/退出登录全数在场 |
| 06 登录 | shots/06-login.png | app-06-login.png | 结构一致 | 品牌标+基址（持久化 ws://10.0.2.2:5201）+用户 ID+主按钮+开发模式注记 |
| 07 建群 | shots/07-group-create.png | app-07-group-create.png | 结构一致 | 名称/描述/TTL 四档（永久/1/7/30 天）/初始成员 chip/创建钮 |
| 08 组队 | shots/08-party-voice.png | app-08-party.png / app-08-voice.png | 空态结构一致 | 组队空态+创建钮、语音控制面两钮；成员名册/房间列表需平面可达（发现 2） |
| 09 设备 | shots/09-devices.png | app-09-devices.png | 结构一致 | 本设备卡（android/设备服务未连接=dev 栈无 notification 服务的如实态）/在线设备/顶号契约文案/游戏在线状态偏好开关/离线推送注记 |
| 10 群设置 | shots/10-group-settings.png | app-10-group-settings-owner.png / app-10-group-settings-member.png | 结构一致 | 群名/成员(2)/我的群昵称/成员列表（owner chip）/管理行（添加成员/退出群组）/「协议面暂无群解散能力」禁用注记与稿一致 |

## §2.3 气泡 18/尾角 6 实证

发送侧 mine 气泡右下尾角 6dp、其余三角 18dp；接收侧 theirs 左下尾角 6dp。放大裁片：

- `crop-mine-bubble.png`（右下角收紧，对照 `cc023bbc` 的 `bg_bubble_mine.xml`）
- `crop-theirs-bubble.png`（左下角收紧，`bg_bubble_theirs.xml` 镜像）

与稿 `design/prototypes/mobile/chirp.css`（`.bubble` 18 / `.bubble.mine` 右下 6）及 iOS
`ChatView.bubbleShape`（18/6）三方一致。

## 本轮发现

### 发现 1（已修）：今天会话行渲染即崩溃（release-blocking）

`SessionsFragment.kt` 的会话时间戳把 `HH:mm` 格式器用在 `LocalDate` 上
（`UnsupportedTemporalTypeException: HourOfDay`）——任何一条「今天」的会话行一渲染即
FATAL，主线程崩溃退出。首次真实内容渲染暴露（单测从未绑定过带今日时间戳的行）。
修复：格式化对象改为 `ZonedDateTime`（今天取 `HH:mm`，非今天取 `toLocalDate()` 的
`MM-dd`）。门禁：assembleDebug + testDebugUnitTest 122/122 绿，模拟器复测会话行正常渲染。

### 发现 2（记录，不实施）：social/party/voice 平面经 app 网关不可达

移动端单条 ws 连 5201；`chirp_app_sdk_gateway` 只有 auth / chat(ServiceBridge 2xxx) /
sg hub 三条路由，源码无 social/party 转发（`services/app/sdk_gateway/src/main.cc` 零
引用）。dev 栈里 social 8001 / party 7501 / voice 9001 是独立 ws，桌面端直连各自端口，
移动端无第二条连接——因此 **添加好友、创建组队、语音房间在 dev 栈上请求到不了服务**
（UI 仍如实渲染空态/失败 toast，不伪造）。需要网关补 social/party 路由或移动端按桌面
同口径开平面直连，属设计裁决，记账待办，不在本轮实施。

### 发现 3（记录，不实施）：移动端聊天历史/离线渲染缺口

- pipeline `loadHistory` 只读本地 store，dev 装的是 `MemoryMessageStore`（进程/登出即丢）；
  服务端 GET_HISTORY 能力在（chat 侧有校验与分页），移动端未接。
- 重登后消息表/会话列表为空（会话 registry 也是内存态）；服务端 login 投递离线消息本轮
  实测 `Delivering 0 offline messages`（消息已落 MySQL，投递语义需另行核对）。
- 结果：与桌面端（本地持久 store+同步）不同，移动端当前「重登即失忆」。store seam 已
  留好（MessageStore 接口），补持久 store 与/或服务端历史拉取是明确待办。

  【2026-12-05 傍晚复核修正：上条「离线投递 0」的说法不准确——当日 e2e 实证**首次登录会
  投递**（登录后 3 条 CHAT_MESSAGE_NOTIFY 先于 GET_HISTORY 应答到达，bell badge 同步
  置 1，聊天窗首开 3 行即通知喂数）；「Delivering 0」是已投递过之后的第二次登录（服务端
  按投递标记不重投）。两项待办均已落地：GET_HISTORY 拉取 `aaf721543`、持久 store+会话
  列表播种 `c1117166`，e2e 证据 app-11～app-14，详见 todo.md MOBILE-PLANE 两勾选行。】

### 环境旁记

- 语音服务在本轮 stack-up 里 `bind: Address already in use` 启动失败（9001 被占），
  与发现 2 无关（网关本就无语音路由）。
- AVD `seep-demo` `hw.ramSize` 1536M→3072M：1536M 下 SystemUI ANR 循环会吞输入，
  3072M+6 核后稳定；维持 3072M。

## 残余

- 用户真机目验（UI 闭项）未做，口径留给用户。
- 文案为 ASCII（`adb shell input text` 不支持 CJK；`cmd clipboard` 在 API 33 无实现），
  气泡/布局几何不受影响；真机中文文案目验随用户闭项。
