# AGENTS.md

给在本仓库工作的 agent 的约定。项目全貌、设计决策与缺陷记录见 [docs/architecture.md](docs/architecture.md)，
安装与使用见 [README.md](README.md) / [README_zh.md](README_zh.md)。本文只写「怎么改代码才不会出事」。

## 项目一句话

浏览器网页（`host/web/index.html`）→ Python 桥接（`host/bridge/bridge.py`）→ 串口 115200 文本协议 →
XIAO ESP32 固件（`firmware/`，PlatformIO + Arduino 框架）→ I2C 驱动 Grove 16-Channel PWM Driver (PCA9685) → 舵机式 PWM 驱动气泵与电磁阀。
控制的是真实物理设备，气泵空转会烧，安全兜底（上电清零 + 看门狗）在固件里，不在网页。

## 验证命令

| 场景 | 命令 |
|---|---|
| 同步 Python 依赖（首次或依赖变动） | `uv sync`（直接 `uv run` 也会自动同步） |
| 宿主机固件单测（无需硬件） | `uvx --from platformio pio test -d firmware -e native`（已安装 `pio` 时可直接 `pio test -d firmware -e native`） |
| 宿主机桥接单测（无需硬件） | `uv run -m unittest discover -s tests/unit -v` |
| 编译固件（不上传） | `uv run sucker build -e xiao_esp32c3 -e xiao_esp32s3`（或 `uvx --from platformio pio run -d firmware -e xiao_esp32c3 -e xiao_esp32s3`） |
| 编译并烧录 | `uv run sucker flash -e xiao_esp32c3 [-p /dev/ttyACM0]` |
| Python 语法检查 | `uv run -m py_compile host/cli.py host/bridge/bridge.py tests/unit/test_bridge.py tests/unit/test_cli.py tests/hil/serial_test.py tests/e2e/ui_test.py` |
| 固件层测试（需接板子） | `uv run tests/hil/serial_test.py --seq` |
| 看门狗回归压测（需接板子） | `uv run tests/hil/serial_test.py --stress 40`，`"ev":"watchdog"` 次数必须为 0 |
| 端到端（需服务已运行） | `uv run tests/e2e/ui_test.py` |

**任何行为改动后至少跑一遍 `uvx --from platformio pio test -d firmware -e native` + `uv run -m unittest discover -s tests/unit -v` + 固件编译；有硬件时再跑 `--stress 40` + `ui_test.py`**（[docs/architecture.md](docs/architecture.md) §12.4）。

## 规则表（每条规则必须有强制手段，只靠文档的规则等于没有）

| 规则 | 强制手段 |
|---|---|
| Python 依赖与命令统一由 `uv` / `uvx` 管理，禁止直接用 `python3 -m` / `pip` | 根目录 `pyproject.toml` + `uv.lock` 为单一依赖源；统一 CLI 入口 `host/cli.py`（`uv run sucker`）封装日常操作；review 检查 |
| 改行为必须同步 `docs/architecture.md` | review 检查；`docs/architecture.md` 页脚声明 |
| 看门狗超时 ≥ 6000 ms（心跳 1500 ms 的 4 倍） | 桥接 `clamp_watchdog()` + 固件 `Controller::setWatchdogMs()` 双重钳位 + `native` / `tests/unit` 双端单测断言 |
| 改通道映射 / I2C 地址只改 `firmware/include/config.h` | 改完后必须同步 `README.md` / `README_zh.md` 接线表、`docs/architecture.md` §2.1、`host/web/index.html` 接线说明（以 `config.h` 为准） |
| 修 bug 先写失败的回归测试再改实现 | 固件补 `firmware/test/test_controller/test_main.cpp`，上位机补 `tests/unit/test_bridge.py`，使用 `.agents/skills/tdd` |
| 测试断言用唯一标识（如 `"ev":"watchdog"` 而非 `watchdog`） | `docs/architecture.md` §9.4 的教训；review 检查 |
| 输出信号默认 50Hz 舵机式 PWM（544~2400 us），不要默认改成高低电平 | `config.h` 默认 `OutMode::Servo`；厂家模块收的是舵机信号 |
| `sucker web` 默认绑定 `0.0.0.0`（Demo 阶段默认支持局域网 / NetBird 访问，开放时在横幅输出无认证提示；`--no-lan` 可限制仅本机） | `tests/unit/test_cli.py` 断言；`bridge.py` 底层接口仍保留 `host="127.0.0.1"` / `lan=False` 默认值与无认证横幅提示 |

## 固件改动的三个雷区（来自实测缺陷与硬件特性，详见 `docs/architecture.md` §9）

1. **`loop()` 里 `millis()` 的取值必须在串口处理之后**，且看门狗比较用有符号强转
   `static_cast<int32_t>(now - lastCmdAt)`。挪动 `now` 的位置会让看门狗在刚收到命令时随机误触发。
2. **PCA9685 独立寄存器保持**：MCU 复位时不会自动清零外部 PCA9685。`setup()` 第一步必须在等串口之前先执行 `g_ctrl.begin()` 把 16 个通道全部拉关，且严禁在 `setup()` 中无限阻塞等待 `while (!Serial)`。
3. **USB-CDC 写超时与心跳余量**：ESP32 USB-CDC 必须保留 `Serial.setTxTimeoutMs(10)` 防拔线阻塞 `loop()`；心跳间隔（1500 ms）和看门狗下限（6000 ms）是一对，改任意一个都要重新核算余量。

## 项目内可用的 skill（`.agents/skills/`，选自 pstack，许可见 PSTACK-LICENSE）

三个，各管一个时刻：

| Skill | 什么时候用 |
|---|---|
| `tdd` | 修 bug 时：先写失败的重现测试，再修 |
| `correct` | 同一类错误第二次出现时：在最高层级（架构 > 类型 > lint/CI > 测试 > 文档）消灭它，并更新上面的规则表 |
| `interrogate` | 交付前：对 diff 做多模型对抗评审（本仓库控制物理设备，值得） |
