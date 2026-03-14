# RV1106 YOLOv5 部署交付包

本交付包提供了一套完整的 YOLOv5 目标检测算法在瑞芯微 RV1106（Lockzhiner 凌智核心板）模组上的部署方案，包含源码、RKNN 模型、上位机测试工具及详细的操作说明文档。
交付包百度云网盘：

通过网盘分享的文件：LockzhinerVisionModuleWorkSpace.7z
链接: https://pan.baidu.com/s/1WtopdO_ds9UAELduXOk3Zg?pwd=mbba 提取码: mbba 
--来自百度网盘超级会员v8的分享


## 1. 文档阅读导航 (Reading Guide)

为了帮助您快速上手并避免踩坑，请严格按照以下顺序阅读配套文档。

**《RV1106 文件说明书》** 作为全局参考字典，在任何阶段找不到文件或工具路径时，请随时查阅。

Plaintext

```
[ 🚀 当前文档: README.md ]
(必读：项目入口总览，官方环境与烧录指引索引)
        |
        v
[ 1. RV1106 视觉模组接口对接说明书.md ]
(应用侧：跑通拉流 Demo，发送控制指令，使用 OTA 进行固件更新)
        |
        v
[ 2. RV1106 内部算法说明书.md ] <-----------> [ 3. RV1106 文件说明书.md ]
(底层侧：熟悉 Docker 交叉编译环境，                 (全局字典：查阅整个工程的文件结构、
 理解多线程 C++ 源码逻辑与构建)                     源码位置、第三方库与工具路径)
```

------

## 2. 官方文档推荐阅读 (Official References)

本方案基于凌智官方 (LockzhinerVisionModule) 的 SDK 开发。在进行底层硬件连线、固件烧录以及配置 Docker 交叉编译环境时，请**务必优先参考**以下官方提供的权威文档：

### 🔌 硬件连接与镜像烧录

涵盖如何通过 Type-C 连接设备、安装 RNDIS 驱动、使用 SocToolKit 烧录基础镜像：

- 📄 **镜像烧写说明**: [burn_image.md](https://gitee.com/LockzhinerAI/LockzhinerVisionModule/blob/master/docs/introductory_tutorial/burn_image.md)
- 📄 **SSH 登录与网络配置**: [connect_device_using_ssh_new.md](https://gitee.com/LockzhinerAI/LockzhinerVisionModule/blob/master/docs/introductory_tutorial/connect_device_using_ssh_new.md)

### 🐧 开发环境搭建 (Docker)

涵盖如何拉取官方 Docker 镜像、映射工程目录、安装交叉编译工具链 (`arm-rockchip830-linux-uclibcgnueabihf`)：

- 📄 **开发环境搭建指引**: [development_environment.md](https://gitee.com/LockzhinerAI/LockzhinerVisionModule/blob/master/docs/introductory_tutorial/development_environment.md)
- 📄 **常见问题排查 (F&Q)**: [faq.md](https://gitee.com/LockzhinerAI/LockzhinerVisionModule/blob/master/F&Q/faq.md)

### 🧠 YOLOv5 官方例程参考

本工程的 C++ 推理代码基于官方 D10 例程进行了深度二次开发（加入了网络推流与 OTA 机制）。您可以参考官方原版例程了解基础的 RKNN API 调用：

- 📄 **YOLOv5 D10 源码树**: [Cpp_example/D10_yolov5](https://gitee.com/LockzhinerAI/LockzhinerVisionModule/tree/master/Cpp_example/D10_yolov5)