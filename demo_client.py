import cv2
import socket
import threading
import json
import time
import sys
import signal

# ================= 配置区域 =================
MODULE_IP = "10.1.1.144"
PORT_VIDEO = 8888
PORT_DATA = 8889

# 调试开关：如果为 True，会打印收到的原始字符串，方便排查格式问题
DEBUG_RAW_DATA = False

# ================= 全局控制 =================
stop_event = threading.Event()


def signal_handler(sig, frame):
    print("\n[!] 正在停止程序，请稍候...")
    stop_event.set()


signal.signal(signal.SIGINT, signal_handler)
signal.signal(signal.SIGTERM, signal_handler)


def video_thread():
    video_url = f"tcp://{MODULE_IP}:{PORT_VIDEO}"
    print(f"[-] 正在连接视频流: {video_url} ...")

    cap = cv2.VideoCapture(video_url)
    cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)  # 极低延迟设置

    if not cap.isOpened():
        print("[x] 视频流连接失败！请检查模组是否启动 Mode 3")
        return

    print("[+] 视频流已连接，按 'q' 键退出预览窗口")

    while not stop_event.is_set():
        ret, frame = cap.read()
        if not ret:
            print("[!] 视频流断开 (EOF)")
            break

        # 显示画面
        cv2.imshow("RV1106 Module View", frame)
        if cv2.waitKey(1) & 0xFF == ord('q'):
            stop_event.set()
            break

    cap.release()
    cv2.destroyAllWindows()
    print("[-] 视频线程已退出")


def data_thread():
    print(f"[-] 正在连接数据端口: {PORT_DATA} ...")

    client = None
    buffer = ""

    while not stop_event.is_set():
        try:
            if client is None:
                client = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                client.settimeout(2.0)
                client.connect((MODULE_IP, PORT_DATA))
                print("[+] 数据服务已连接！发送心跳...")
                client.send('{"cmd":"ping"}'.encode())
            try:
                chunk = client.recv(4096).decode(errors='ignore')
                if not chunk:
                    print("[!] 数据连接断开")
                    client.close()
                    client = None
                    continue

                buffer += chunk

                # [核心修复] 使用 \n 作为通用分隔符，而不是严格的 \r\n
                while "\n" in buffer:
                    line, buffer = buffer.split("\n", 1)
                    line = line.strip()  # 这一步会自动去掉 \r 和空格

                    if not line: continue  # 跳过空行

                    if DEBUG_RAW_DATA:
                        print(f"[RAW] {line}")

                    try:
                        # === JSON 解析 ===
                        data = json.loads(line)

                        if "ack" in data:
                            print(f"<-- 心跳回应: {data}")

                        if "objs" in data:
                            fps = data.get("fps", 0)
                            objs = data.get("objs", [])

                            # 格式化输出
                            if len(objs) > 0:
                                print(f"\n--- FPS: {fps:.1f} | Targets: {len(objs)} ---")
                                for obj in objs:
                                    # 获取字段，提供默认值防止报错
                                    cls_id = obj.get("id", -1)
                                    score = obj.get("prob", 0.0)
                                    rect = obj.get("rect", [0, 0, 0, 0])

                                    # 解包坐标
                                    if len(rect) == 4:
                                        x, y, w, h = rect
                                        # 按照您的要求输出详细信息
                                        print(f" [Obj] ID={cls_id:<2} Score={score:.2f} | "
                                              f"Rect: x={x:<4} y={y:<4} w={w:<4} h={h:<4}")
                            else:
                                # 只有 FPS 时单行刷新显示，证明程序活着
                                sys.stdout.write(f"\r[Alive] FPS: {fps:.1f} (No Objects detected)")
                                sys.stdout.flush()

                    except json.JSONDecodeError:
                        # 只有在非空行且解析失败时才报错
                        if len(line) > 1:
                            print(f"[Err] JSON解析失败: {line}")

            except socket.timeout:
                continue
            except ConnectionResetError:
                print("[!] 连接重置，正在重连...")
                client.close()
                client = None
                time.sleep(2)

        except Exception as e:
            if not stop_event.is_set():
                print(f"[!] 数据连接错误: {e}，3秒后重试...")
                if client: client.close(); client = None
                time.sleep(3)

    if client: client.close()
    print("[-] 数据线程已退出")


if __name__ == "__main__":
    print("=======================================")
    print("   RV1106 模组客户端测试工具 (Fix)    ")
    print("=======================================")
    print("按 Ctrl+C 停止程序\n")

    t_video = threading.Thread(target=video_thread)
    t_data = threading.Thread(target=data_thread)

    t_video.start()
    t_data.start()

    while not stop_event.is_set():
        time.sleep(0.5)

    t_video.join()
    t_data.join()
    print("\n[Bye] 程序结束。")
