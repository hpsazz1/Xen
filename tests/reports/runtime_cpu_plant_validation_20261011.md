# 完整Runtime CPU合成闭环回归

使用实际Runtime启动、队列、CPU Detector预处理/ONNX推理/后处理、Aim、最终派发与反馈；仅采集和鼠标由现有接口替换，不新增生产hook。自有350字节模型把32×32灰度映射到检测框中心；内存鼠标按每count 0.15源像素改变下一帧灰度，并独立核对实际Detector框。不是预先填写Detection，也不是总是成功的零输出鼠标。

覆盖未武装、12帧非零反馈、失焦后的第一帧/持续停发、恢复焦点但保持旧按键、健康后松按恢复、两帧之间失焦又恢复的持久epoch、急停第一帧、同实例重启在输入健康时恢复武装且不继承保持键、显式武装后的后端失败锁存急停。每帧核对像素独立oracle，协议ACK和物理E字段始终不可用。新接管允许平滑/整数化导致首帧无命令，连续四个新帧必须恢复派发。

源证据使用真实SourceContextClient和真实认证编码，只收发127.0.0.1合成报文，不查询真实焦点。应用、屏幕采集、SendInput、KMBOX/MAKCU、游戏、原生UI及GPU均不运行；构建部署的DLL不等于执行对应Provider。明确关闭所有辅助动作与GSI，提供已READY的MemoryMouse使Runtime不创建设备后端。

模型可由Python标准库重建：`python -B tests/fixtures/generate_runtime_cpu_plant_fixture.py`。
按[ONNX ReduceMean-13](https://onnx.ai/onnx/operators/onnx__ReduceMean.html#reducemean-13)全维均值和[Mul-13](https://onnx.ai/onnx/operators/onnx__Mul.html#mul-13)广播契约构造自有权重，沿用仓库wire编码helper，不复制上游实现或下载模型。模型SHA-256为119deb0d42fc8777f1e890f288145d8cd2d72ac540d52ea56d4030e065d9aaa8。

本批没有生产缺陷修复。首次失败来自测试要求重新接管第一帧必须出命令，诊断对照显示初次接管同样无命令；另有新增诊断引用不存在的trusted字段造成一次编译失败，已改为available。原日志保留，不计作生产反例。

Release目标runtime_cpu_plant_tests，CTest同名，超时30秒，无外部模型要求。相关消费者验证为runtime_aim_frame_tests与runtime_start_failure_tests。该证据不证明模型精度、实际游戏效果、性能改进、所有在途交错、最终检查之后的撤销或真实物理E；控制参数和Provider选择没有改动。
## 可选的隔离长稳

在仓库根从 NVIDIA Release 构建目录单独运行下列命令。使用 CPUExecutionProvider 和仓库内 32×32 夹具。单进程按单调时钟连续运行，未武装期间逐帧检查处理进度、目标、回执和零派发，再走既有恢复断言。常规 CTest 仍用原参数和超时。

~~~powershell
cmake --build build/nvidia --config Release --target runtime_cpu_plant_tests
build/nvidia/Release/runtime_cpu_plant_tests.exe tests/fixtures/runtime_cpu_plant.onnx --soak-seconds 3612
~~~

时长只接受 1 至 86400 整数秒。按 [from_chars](https://eel.is/c++draft/charconv.from.chars) 同时检查错误和未消费字符，拒绝把错误输入截成短测。使用 [steady_clock](https://eel.is/c++draft/time.clock.steady) 避免墙钟调整影响实际时长。外部采样用 scripts/measure_process_resources.ps1 核对进程身份，[PrivateMemorySize64](https://learn.microsoft.com/en-us/dotnet/api/system.diagnostics.process.privatememorysize64) 统计私有内存，工作集、句柄、线程和显存分列。没有 GPU 实例时记录缺测。只依据规范语义实现，未引入外部代码或许可依赖。真实采集、GPU 推理和物理设备各需另行验证。
