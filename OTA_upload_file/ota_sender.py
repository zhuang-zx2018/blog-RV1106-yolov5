# Author(s):    Pinkman
# Date:         2026/1/28
# Time:         22:53

# Your code starts here
import socket
import tarfile
import os
import sys
import time
from pathlib import Path

FILE = Path(__file__).resolve()
ROOT = FILE.parents[0]
os.chdir(ROOT)
# ================= 配置区域 =================
TARGET_IP = "10.1.1.144"  # 板子 RNDIS IP
TARGET_PORT = 9000  # OTA 端口
# 需要打包上传的文件清单
FILES_TO_UPDATE = [
    "yolov5_main",  # 主程序
    "yolov5s_rv1106.rknn",  # 模型
    "label.txt",  # 类别标签
    "anchors_yolov5.txt"  # 锚点文件
]


# ===========================================

def create_update_package(output_filename="update.tar"):
    print(f"📦 正在打包文件到 {output_filename}...")
    with tarfile.open(output_filename, "w") as tar:
        for name in FILES_TO_UPDATE:
            if os.path.exists(name):
                print(f"   - 添加: {name}")
                tar.add(name)
            else:
                print(f"❌ 错误: 找不到文件 {name}，无法打包！")
                return False
    return True


def send_ota_package(package_path):
    print(f"🚀 连接设备 {TARGET_IP}:{TARGET_PORT}...")
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.connect((TARGET_IP, TARGET_PORT))

        # 1. 等待握手
        print("⏳ 等待设备就绪...")
        msg = s.recv(1024)
        if b"READY" not in msg:
            print(f"❌ 握手失败: {msg}")
            return

        # 2. 发送文件
        file_size = os.path.getsize(package_path)
        print(f"📤 开始发送固件 (大小: {file_size / 1024:.2f} KB)...")

        sent_bytes = 0
        with open(package_path, 'rb') as f:
            while True:
                data = f.read(4096)
                if not data: break
                s.send(data)
                sent_bytes += len(data)
                # 简单的进度条
                sys.stdout.write(f"\r   进度: {sent_bytes / file_size * 100:.1f}%")
                sys.stdout.flush()

        print("\n✅ 发送完毕！等待设备解包重启...")
        s.close()

    except Exception as e:
        print(f"\n❌ 通信错误: {e}")


if __name__ == "__main__":
    # 1. 检查文件是否存在
    missing = [f for f in FILES_TO_UPDATE if not os.path.exists(f)]
    if missing:
        print(f"❌ 缺少必要文件: {missing}")
        sys.exit(1)

    # 2. 打包
    if create_update_package():
        # 3. 发送
        send_ota_package("update.tar")
        # 清理临时包
        if os.path.exists("update.tar"):
            os.remove("update.tar")
