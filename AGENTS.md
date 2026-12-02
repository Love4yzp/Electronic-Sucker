# AGENTS.md

给在本仓库工作的 agent 的约定。项目全貌、安全架构与缺陷记录见 [docs/architecture.md](docs/architecture.md)，对外协议规范见 [docs/protocol.md](docs/protocol.md)，安装与使用见 [README.md](README.md) / [README_zh.md](README_zh.md)。本文只写「怎么改代码才不会出事」。

## 项目一句话

任意上位机（机械臂工控机、`reCamera`、PLC、脚本、第三方网页）──（USB-CDC / 板载 UART1 / Wi-Fi WebSocket / HTTP REST 四端同构 JSON 协议）──▶ XIAO ESP32 纯 **ESP-IDF v5.5+** 固件（`firmware/`）──▶ 原生 `driver/i2c_master` 驱动 Grove 16-Channel PWM Driver (PCA9685) ──▶ 50 Hz 舵机式 PWM 驱动双区气泵与电磁阀。
**无宿主机桥接服务、无内置控制面板网页**；控制的是真实物理设备，气泵空转会烧，安全兜底（上电硬件清零 + 单任务独占 I2C + 看门狗 + 只读不喂狗）全部在固件内闭环。

## 验证命令

| 场景 | 命令 |
|---|---|
| 宿主机核心单测（无需硬件，秒跑） | `uv run sucker test-core`（等价 `cmake -S firmware/host_test -B firmware/build-host-test -G Ninja && cmake --build firmware/build-host-test && ctest --test-dir firmware/build-host-test --output-on-failure`） |
| Python CLI 单测（无需硬件） | `uv run -m unittest discover -s tests/unit -v` |
| 编译全板型固件（不烧录） | `uv run sucker build -t esp32c3 -t esp32s3 -t esp32c6` |
| 编译并烧录 | `uv run sucker flash -t esp32c3 [-p /dev/ttyACM0]` |
| Python 语法检查 | `uv run -m py_compile host/cli.py tests/unit/test_cli.py tests/hil/device_test.py` |
| 真机全链路 HIL 压测（需接板子） | `uv run tests/hil/device_test.py --all`（USB 40 轮 + HTTP 15 连发无泄漏 + WS 40 轮 + 只读轮询不喂狗 6s 停泵，`"ev":"watchdog"` 误触发必须为 0） |

**任何行为改动后至少跑一遍 `uv run sucker test-core` + `uv run -m unittest discover -s tests/unit -v` + 三目标固件编译；有硬件时再跑 `uv run tests/hil/device_test.py --all`。**

## 规则表（每条规则必须有强制手段，只靠文档的规则等于没有）

| 规则 | 强制手段 |
|---|---|
| Python 依赖与命令统一由 `uv` 管理，禁止直接用 `python3 -m` / `pip` | 根目录 `pyproject.toml` + `uv.lock` 为单一依赖源；统一 CLI 入口 `host/cli.py`（`uv run sucker`）；review 检查 |
| 固件全系使用原生 ESP-IDF v5.5+（CMake + `idf.py`），禁用 Arduino 与第三方 Arduino 库 | `firmware/CMakeLists.txt` + `firmware/sdkconfig.defaults*`；review 检查 |
| 绝不将私有 Wi-Fi SSID/密码明文写入 Git 跟踪文件 | 本地覆盖统一写 `firmware/sdkconfig.local.defaults`（`.gitignore`）；`.github/workflows/ci.yml` 与 `release.yml` 自动门禁阻断非空默认凭证 |
| 发版统一走 Git Tag 触发云端洁净构建，不在本地手工打公网 `.bin` | 推新 `v*` Tag（如 `git tag -a v3.0.1 && git push origin v3.0.1`）自动触发 `.github/workflows/release.yml`：过单测 → `espressif/idf:v5.5.4` 编 C3/S3/C6 合并固件 → 发 GitHub Release |
| 改行为必须同步 `docs/architecture.md` 与 `docs/protocol.md` | review 检查；文档页脚声明 |
| 看门狗超时非 0 下限 `>= 6000 ms`，且只读查询与畸形输入绝不喂看门狗 | `Controller::clampWatchdog()` + `Protocol` 仅控制/保活命令调 `touch()` + `host_test` 与 `device_test.py --watchdog-safety` 双端断言 |
| 改通道映射 / I2C 地址只改 `firmware/components/sucker_core/include/sucker/config.h` 或 `Kconfig.projbuild` | 改完后必须同步 `README.md` / `README_zh.md` 接线表、`docs/architecture.md` |
| 修 bug 先写失败的回归测试再改实现 | 固件核心补 `firmware/host_test/test_controller.cpp`，CLI 补 `tests/unit/test_cli.py`，硬件缺陷补 `tests/hil/device_test.py` |
| 测试断言用唯一标识（如 `"ev":"watchdog"` 而非 `watchdog`） | `docs/architecture.md` 缺陷记录；review 检查 |
| 输出信号默认 50 Hz 舵机式 PWM（544~2400 us），不要默认改成高低电平 | `config.h` 默认 `OutMode::Servo`；厂家模块收的是舵机信号 |

## 固件改动的五个雷区（来自实测缺陷与硬件特性，详见 `docs/architecture.md`）

1. **`controlTask` 排空队列后才能取 `now = board_now_ms()`**，且看门狗比较必须用有符号强转 `static_cast<int32_t>(now - lastCmdAt_)`；且 `status` / 畸形行绝不能调用 `touch()`。
2. **PCA9685 独立寄存器保持**：MCU 复位不自动清零 PCA9685。`app_main()` 必须在初始化串口和 Wi-Fi 之前先执行 `g_ctrl.begin()` 单字节写 `ALLLED_ON_H=0x00` / `ALLLED_OFF_H=0x10` 将 16 路硬件全关。
3. **单任务独占 I2C + HTTP 同步 RPC**：任何网络/串口任务严禁直接调 `Controller` 或 `Pca9685Driver`，必须经 `cmdQueue` 串行化；HTTP 通过 `replySem` 同步拿真实结果再返回。
4. **`esp_http_server` 自定义 `close_fn` 必须显式调用 `close(sockfd)`**：设置 `cfg.close_fn` 后 IDF 不再自动关闭底层 fd，漏调会在 7 次短连接后耗尽 socket 导致 `Connection reset by peer`（`device_test.py` 已带 15 连发回归测试）。
5. **USB Serial/JTAG 与 UART1 协议流防污染 + 写超时**：`sdkconfig.defaults` 保持关闭控制台日志向串口输出；USB 写超时锁定 `10 ms` 防拔线阻塞；`UART1 RX` 强制内部上拉；`XIAO ESP32C6` 必须初始化 `GPIO3`/`GPIO14` RF 天线开关。

## 项目内可用的 skill（`.agents/skills/`，选自 pstack，许可见 PSTACK-LICENSE）

| Skill | 什么时候用 |
|---|---|
| `tdd` | 修 bug 时：先写失败的重现测试，再修 |
| `correct` | 同一类错误第二次出现时：在最高层级（架构 > 类型 > lint/CI > 测试 > 文档）消灭它，并更新上面的规则表 |
| `interrogate` | 交付前：对 diff 做多模型对抗评审（本仓库控制物理设备，值得） |
