#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <signal.h>
#include <pthread.h>
#include <errno.h>
#include <sys/stat.h>

#include <lockzhiner_vision_module/edit/edit.h>
#include "yolov5.h"
#include "opencv2/core/core.hpp"
#include "opencv2/highgui/highgui.hpp"
#include "opencv2/imgproc/imgproc.hpp"
#include <lockzhiner_vision_module/core/logger.h>
#include <chrono>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <memory> // For std::shared_ptr

// =========================================================
// 全局变量与默认配置
// =========================================================
#define CONFIG_PATH "/root/module_config.txt"
// 运行时参数 (默认值)
float g_conf_threshold = 0.5f;
float g_nms_threshold = 0.45f;
int g_target_fps = 25;
bool g_is_inference_paused = false;
volatile bool is_ota_updating = false;
int data_client_sock = -1;

// 端口定义
#define PORT_VIDEO 8888
#define PORT_DATA  8889
#define PORT_OTA   9000
#define DETECT_INTERVAL 1

// 分辨率
int model_width = 640;
int model_height = 640;

// 显示/推流分辨率
int width = 640;
int height = 480;

extern int obj_class_num;
char *lable;
int leftPadding;
int topPadding;

// 运行状态标志
std::atomic<bool> g_app_running(true);

// [新增] 智能指针类型定义 (Zero-Copy)
using FramePtr = std::shared_ptr<cv::Mat>;

// =========================================================
// [修改] 通用线程安全队列 (支持 覆盖 和 阻塞 两种模式)
// =========================================================
template <typename T>
class SafeQueue {
public:
    SafeQueue(size_t max_size = 2) : max_size_(max_size) {}

    // 模式1: 覆盖旧数据 (用于 Capture -> Inference 和 Inference -> Output 非阻塞模式)
    // 保证消费者拿到的是最新帧，且生产者永不阻塞
    void push_overwrite(T item) {
        std::lock_guard<std::mutex> lock(mtx);
        if (queue_.size() >= max_size_) {
            queue_.pop(); // 丢弃最旧的
        }
        queue_.push(item);
        cv.notify_one();
    }

    // 模式2: 阻塞等待 (用于 Inference -> Output)
    // 防止内存堆积，如果 Output 卡顿，Inference 会在此暂停
    void push_blocking(T item) {
        std::unique_lock<std::mutex> lock(mtx);
        // 如果队列满，等待
        cv_full.wait(lock, [this]{ return queue_.size() < max_size_ || !g_app_running; });
        if (!g_app_running) return;

        queue_.push(item);
        cv.notify_one();
    }

    // 消费者取数据 (阻塞)
    bool pop(T& item, int timeout_ms = 0) {
        std::unique_lock<std::mutex> lock(mtx);

        // 如果 timeout_ms > 0，使用 wait_for
        if (timeout_ms > 0) {
            if (!cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                [this]{ return !queue_.empty() || !g_app_running; })) {
                return false; // 超时返回 false，但不是程序退出
            }
        } else {
            // 原来的死等逻辑
            cv.wait(lock, [this]{ return !queue_.empty() || !g_app_running; });
        }

        if (!g_app_running && queue_.empty()) return false;

        // 再次检查队列是否为空（防止超时后被唤醒但队列仍空）
        if (queue_.empty()) return false;

        item = queue_.front();
        queue_.pop();
        cv_full.notify_one();
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mtx);
        g_app_running = false; // 确保在锁内更新状态（可选，atomic已保证可见性）
        cv.notify_all();
        cv_full.notify_all();
    }

private:
    std::queue<T> queue_;
    size_t max_size_;
    std::mutex mtx;
    std::condition_variable cv;      // 用于通知消费者 (非空)
    std::condition_variable cv_full; // 用于通知生产者 (非满)
};

// 实例化队列
SafeQueue<FramePtr> g_capture_queue(2); // Queue 1: Capture -> Main
SafeQueue<FramePtr> g_output_queue(3);  // Queue 2: Main -> Output

// =========================================================
// 辅助函数声明
// =========================================================
void save_config();
void load_config();
void signal_handler(int signum);
void process_command_json(const char* json_str, int client_sock); // 改名以区分逻辑
int create_tcp_server_robust(int port);
FILE* open_ffmpeg_pipe(int mode, int width, int height, int fps, const char* target_ip);
void* ota_server_thread(void* arg);

// =========================================================
// [新增] 1. Capture 线程 (采集)
// =========================================================
void capture_worker() {
    fprintf(stderr, "📷 [Capture Thread] Started.\n");

    cv::VideoCapture cap;
    cap.open(0);
    cap.set(cv::CAP_PROP_FRAME_WIDTH, width);
    cap.set(cv::CAP_PROP_FRAME_HEIGHT, height);

    if (!cap.isOpened()) {
        fprintf(stderr, "❌ [Capture] Failed to open camera 0\n");
        g_app_running = false;
        return;
    }
    // 【注意】变量定义在这里
    std::chrono::steady_clock::time_point start, end;
    while (g_app_running) {
        start = std::chrono::steady_clock::now();

        if (is_ota_updating) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        // 分配新内存 (Shared Ptr)
        FramePtr frame = std::make_shared<cv::Mat>();
        cap >> *frame;

        if (frame->empty()) {
            fprintf(stderr, "⚠️ [Capture] Empty frame\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        // 推入队列 (Overwrite 模式)
        g_capture_queue.push_overwrite(frame);

        // FPS 控制
        end = std::chrono::steady_clock::now();
        // 计算耗时（秒）
        double elapsed_ms = std::chrono::duration<double, std::milli>(end - start).count();
        double target_ms = 1000.0 / g_target_fps;
        // 如果处理太快，就睡一会儿
        if (elapsed_ms < target_ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds((long)(target_ms - elapsed_ms)));
        }
    }

    cap.release();
    fprintf(stderr, "📷 [Capture Thread] Stopped.\n");
}

// =========================================================
// [修改] 3. Output 线程 (原 video_stream_worker)
// =========================================================
struct VideoThreadArgs {
    int mode;
    const char* target_ip;
};

void video_stream_worker(VideoThreadArgs args) {
    fprintf(stderr, "🎥 [Video Thread] Started. Mode: %d\n", args.mode);

    FILE* pipe_out = nullptr;
    FramePtr frame_ptr; // 使用智能指针
    size_t frame_size = width * height * 3;

    // FPS 计算变量
    auto last_time = std::chrono::steady_clock::now();
    int frame_counter = 0;

    while (g_app_running) {
        // 1. 从队列取帧 (阻塞)
        if (!g_output_queue.pop(frame_ptr)) {
            break;
        }

        // 2. 如果 OTA 正在进行，暂停推流
        if (is_ota_updating) {
            if (pipe_out) { pclose(pipe_out); pipe_out = nullptr; }
            continue;
        }

        // 3. 管道管理
        if (pipe_out == nullptr) {
            pipe_out = open_ffmpeg_pipe(args.mode, width, height, g_target_fps, args.target_ip);
            if (!pipe_out) {
                // 打开失败，丢弃这一帧，稍后重试
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            // 注意：独立线程中，既可以使用阻塞写入，也可以使用非阻塞。
            // 为了简单稳健，这里使用默认的阻塞写入即可。
            // 因为即使这里卡住，也不会影响主线程的指令接收！
        }

        // 4. 写入管道
        // 注意：frame_ptr->data 指向实际图像数据
        // 如果这里阻塞（例如 Mode 3 没有客户端连接），Output 线程会停在这里
        // 但由于 Main 线程使用了 push_overwrite，主线程不会被这里拖累
        size_t written = fwrite(frame_ptr->data, 1, frame_size, pipe_out);

        // 5. 错误处理 (管道破裂/客户端断开)
        if (written != frame_size) {
            // 如果写入失败 (通常是 Broken Pipe)，关闭管道，下一帧重连
            // fprintf(stderr, "⚠️ [Video Thread] Write failed. Resetting pipe...\n");
            pclose(pipe_out);
            pipe_out = nullptr;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        // 5. FPS 统计 (每秒一次)
        frame_counter++;
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_time).count() >= 1) {
            // fprintf(stderr, "📊 [Output] FPS: %d\n", frame_counter); // 可选日志
            frame_counter = 0;
            last_time = now;
        }
    }

    if (pipe_out) pclose(pipe_out);
    fprintf(stderr, "🎥 [Video Thread] Stopped.\n");
}

// =========================================================
// 主程序 (Level 2: Inference + Control)
// =========================================================
int main(int argc, char *argv[])
{
    // [异常处理] 注册 SIGPIPE 信号处理
    struct sigaction sa;
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGPIPE, &sa, NULL);

    if (argc != 6) {
        fprintf(stderr, "Usage: %s <model_path> <class_num> <label_path> <target_ip> <mode>\n", argv[0]);
        return -1;
    }
    // 加载配置
    load_config();

    obj_class_num = atoi(argv[2]);
    lable = argv[3];
    char* target_ip = argv[4];
    int mode = atoi(argv[5]);

    // -------------------------------------------------------
    // 启动线程
    // -------------------------------------------------------

    // 1. OTA 线程
    if (mode == 3) {
        pthread_t ota_tid;
        pthread_create(&ota_tid, NULL, ota_server_thread, NULL);
    }

    // 2. Data Server
    int data_server_sock = -1;
    if (mode == 3) {
        data_server_sock = create_tcp_server_robust(PORT_DATA);
        if (data_server_sock > 0) fprintf(stderr, "✅ [Net] Data Server Ready on %d\n", PORT_DATA);
    }

    // 3. Output 线程 (原 Video Thread)
    std::thread* output_thread = nullptr;
    if (mode == 1 || mode == 2 || mode == 3) {
        VideoThreadArgs v_args = {mode, target_ip};
        output_thread = new std::thread(video_stream_worker, v_args);
    }

    // 4. [新增] Capture 线程
    std::thread* capture_thread = new std::thread(capture_worker);

    // PC Debug Mode
    lockzhiner_vision_module::edit::Edit* edit = nullptr;
    if (mode == 0) {
        edit = new lockzhiner_vision_module::edit::Edit();
        edit->StartAndAcceptConnection();
    }

    // -------------------------------------------------------
    // 模型初始化
    // -------------------------------------------------------
    rknn_app_context_t rknn_app_ctx;
    object_detect_result_list od_results;
    object_detect_result_list last_results;
    memset(&od_results, 0, sizeof(object_detect_result_list));
    memset(&rknn_app_ctx, 0, sizeof(rknn_app_context_t));
    memset(&last_results, 0, sizeof(object_detect_result_list));

    if (init_yolov5_model(argv[1], &rknn_app_ctx) != 0) return -1;
    init_post_process();

    FramePtr frame; // 智能指针接收
    cv::Mat frame_rgb;
    long long frame_count = 0;
    char json_buffer[1024];

    // [新增] 网络数据缓冲区
    std::string net_buffer;

    fprintf(stderr, "🚀 System Main Loop Ready. Mode: %d\n", mode);

    while (g_app_running)
    {
        // A. OTA 暂停
        if (is_ota_updating) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        // B. 网络连接 (Accept)
        if (mode == 3 && data_server_sock > 0 && data_client_sock < 0) {
            struct sockaddr_in client_addr;
            socklen_t len = sizeof(client_addr);
            int new_sock = accept(data_server_sock, (struct sockaddr *)&client_addr, &len);
            if (new_sock > 0) {
                data_client_sock = new_sock;
                // 设为非阻塞
                int flags = fcntl(data_client_sock, F_GETFL, 0);
                fcntl(data_client_sock, F_SETFL, flags | O_NONBLOCK);
                fprintf(stderr, "🔗 [Data] Client Connected\n");
                net_buffer.clear(); // 新连接清空缓冲
            }
        }

        // C. [修改] 指令处理
        if (data_client_sock > 0) {
            char temp_buf[512];
            // 使用 MSG_DONTWAIT 非阻塞接收
            int n = recv(data_client_sock, temp_buf, sizeof(temp_buf) - 1, MSG_DONTWAIT);

            if (n > 0) {
                temp_buf[n] = '\0';
                // fprintf(stderr, "📨 [Net] Recv: %s\n", temp_buf); // 调试可开
                net_buffer += temp_buf;

                // 循环处理缓冲区中的所有完整 JSON
                while (true) {
                    // 1. 找 JSON 头 '{'
                    size_t start_pos = net_buffer.find('{');
                    if (start_pos == std::string::npos) {
                        // 如果连 '{' 都没有，说明缓冲区里全是垃圾数据，或者还是空的
                        // 但为了防止缓冲区无限增长，如果数据很长但没有 '{'，可以清理一下
                        if (net_buffer.length() > 1024) net_buffer.clear();
                        break;
                    }

                    // 2. 找 JSON 尾 '}' (从 start_pos 之后开始找)
                    size_t end_pos = net_buffer.find('}', start_pos);
                    if (end_pos == std::string::npos) {
                        // 有头没尾，说明包还没收全，等待下一次 recv
                        break;
                    }

                    // 3. 提取完整指令 (包含 '{' 和 '}')
                    // 长度 = end_pos - start_pos + 1
                    std::string cmd = net_buffer.substr(start_pos, end_pos - start_pos + 1);

                    // 4. 执行指令
                    fprintf(stderr, "🔧 [Net] Processing: %s\n", cmd.c_str());
                    process_command_json(cmd.c_str(), data_client_sock);

                    // 5. 从缓冲区移除已处理的数据
                    // 把 end_pos 之前（包括它自己）的所有数据都删掉
                    net_buffer.erase(0, end_pos + 1);
                }
            }
            // 处理连接断开的情况
            else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                fprintf(stderr, "🔌 [Data] Client Lost\n");
                close(data_client_sock);
                data_client_sock = -1;
                net_buffer.clear();
            }
        }

        // D. 暂停推理逻辑
        if (g_is_inference_paused) {
            // 如果暂停了，只发心跳包或空转，不推理
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            // 即使暂停，也要消耗 Capture 队列，防止堆积 (虽然 Overwrite 模式不怕堆积，但最好清空)
            FramePtr dump_frame;
            g_capture_queue.pop(dump_frame);
            continue;
        }


        // E. 获取输入帧 (从 Capture Thread)
        // 这样即使摄像头没数据，每 10ms 也会循环一次，保证网络 recv 能被执行
        if (!g_capture_queue.pop(frame, 10)) {
            // 如果是因为超时没取到数据，且程序还在运行，则继续循环处理网络
            if (g_app_running) {
                // fprintf(stderr, "."); // 可选：打印点表示空转
                continue;
            } else {
                break; // 程序真正退出
            }
        }

        if (frame->cols != width || frame->rows != height) {
            cv::resize(*frame, *frame, cv::Size(width, height));
        }
        if (!frame->isContinuous()) *frame = frame->clone();

        // F. 推理 (Inference)
        if (frame_count % DETECT_INTERVAL == 0)
        {
            // 1. 预处理
            cv::cvtColor(*frame, frame_rgb, cv::COLOR_BGR2RGB);
            cv::Mat letterboxImage = letterbox(frame_rgb);

            if (!letterboxImage.empty()) {
                // Zero-Copy: 拷贝图像数据到 NPU 映射内存
                memcpy(rknn_app_ctx.input_mems[0]->virt_addr, letterboxImage.data, model_width * model_height * 3);

                // 推理
                if (inference_yolov5_model(&rknn_app_ctx, &od_results, g_conf_threshold, g_nms_threshold) == 0)
                {
                    // [结果持久化] 推理成功，更新“最后一次结果”
                    memcpy(&last_results, &od_results, sizeof(object_detect_result_list));

                    // -----------------------------------------------------
                    // [Mode 3] 发送 JSON 数据到 TCP 8889
                    // -----------------------------------------------------
                    if (mode == 3 && data_client_sock > 0 && od_results.count > 0) {
                        // 构建 JSON 字符串 (简化版，无需第三方库)
                        // 格式: {"fps":25.0, "objs":[{"id":1, "prob":0.8, "rect":[x,y,w,h]}, ...]}
                        int offset = snprintf(json_buffer, sizeof(json_buffer), "{\"fps\":%.1f, \"objs\":[", (float)g_target_fps);

                        for(int i=0; i<od_results.count; i++) {
                             object_detect_result *det = &od_results.results[i];
                             int sX = det->box.left; int sY = det->box.top;
                             int eX = det->box.right; int eY = det->box.bottom;
                             mapCoordinates(&sX, &sY); mapCoordinates(&eX, &eY);
                             offset += snprintf(json_buffer + offset, sizeof(json_buffer) - offset,
                                      "{\"id\":%d,\"prob\":%.2f,\"rect\":[%d,%d,%d,%d]}%s",
                                      det->cls_id, det->prop, sX, sY, eX-sX, eY-sY,
                                      (i == od_results.count - 1) ? "" : ",");
                        }
                        snprintf(json_buffer + offset, sizeof(json_buffer) - offset, "]}\r\n");
                        send(data_client_sock, json_buffer, strlen(json_buffer), MSG_NOSIGNAL);
                    }

                    // Mode 2 仍保持 stderr 输出
                    else if (mode == 2 && od_results.count > 0) {
                         for(int i=0; i<od_results.count; i++) {
                            // ... 原有的 stderr 输出逻辑 ...
                            object_detect_result *det = &od_results.results[i];
                             int sX = det->box.left; int sY = det->box.top;
                             int eX = det->box.right; int eY = det->box.bottom;
                             mapCoordinates(&sX, &sY); mapCoordinates(&eX, &eY);
                             fprintf(stderr, "x=%d y=%d w=%d h=%d; classid=%d; confidence=%.2f\n",
                                    sX, sY, eX-sX, eY-sY, det->cls_id, det->prop);
                        }
                    }
                }
            }
        }

        // G. 画图 (Draw) - 依然在 Main 线程，因为 Draw 需要推理结果
        draw_detections(last_results.count, last_results.results, *frame, mapCoordinates);

        // H. 输出分发 (Output)
        if (mode == 1 || mode == 2 || mode == 3) {
            // [修改点 - 方案B] 使用 Overwrite 模式
            // 原来是 push_blocking，如果 Output 线程卡在 ffmpeg (无客户端连接)，会导致队列满，
            // 进而导致 Main 线程在此死锁，无法处理网络指令。
            // 改为 push_overwrite 后，如果 Output 卡住，队列会丢弃最旧的帧，
            // Main 线程不会阻塞，可以继续循环处理 Port 8889 的指令。
            g_output_queue.push_overwrite(frame);
        } else if (mode == 0 && edit != nullptr) {
            edit->Print(*frame);
        }


        frame_count++;
    }

    // 退出清理
    g_app_running = false;
    g_capture_queue.stop();
    g_output_queue.stop();

    if (capture_thread->joinable()) capture_thread->join();
    if (output_thread && output_thread->joinable()) output_thread->join();

    delete capture_thread;
    if (output_thread) delete output_thread;
    if (edit) delete edit;

    release_yolov5_model(&rknn_app_ctx);
    deinit_post_process();
    return 0;
}

// =========================================================
// 辅助函数实现
// =========================================================

// [功能 4] 参数持久化 (掉电保存)
void save_config() {
    FILE *fp = fopen(CONFIG_PATH, "w");
    if (fp) {
        fprintf(fp, "conf=%.2f\n", g_conf_threshold);
        fprintf(fp, "nms=%.2f\n", g_nms_threshold);
        fprintf(fp, "fps=%d\n", g_target_fps);
        fclose(fp);
        fprintf(stderr, "💾 [Config] Saved to %s\n", CONFIG_PATH);
    } else {
        fprintf(stderr, "❌ [Config] Save failed!\n");
    }
}

void load_config() {
    FILE *fp = fopen(CONFIG_PATH, "r");
    if (fp) {
        char line[64];
        while (fgets(line, sizeof(line), fp)) {
            float val_f; int val_i;
            if (sscanf(line, "conf=%f", &val_f) == 1) g_conf_threshold = val_f;
            else if (sscanf(line, "nms=%f", &val_f) == 1) g_nms_threshold = val_f;
            else if (sscanf(line, "fps=%d", &val_i) == 1) g_target_fps = val_i;
        }
        fclose(fp);
        fprintf(stderr, "📂 [Config] Loaded: conf=%.2f, fps=%d\n", g_conf_threshold, g_target_fps);
    } else {
        fprintf(stderr, "⚠️ [Config] Not found, using defaults.\n");
    }
}

// [异常处理] 信号捕获 (防止 SIGPIPE)
void signal_handler(int signum) {
    if (signum == SIGPIPE) {
        // 仅打印警告，不退出
        // fprintf(stderr, "⚠️ [System] SIGPIPE caught (Client disconnected)\n");
    }
}

// [功能 2 & 3] 指令解析 (安全校验 + 心跳)
void process_command_json(const char* buffer, int client_sock) {
    // 1. 基础完整性校验
    if (strlen(buffer) < 2 || strchr(buffer, '{') == NULL || strchr(buffer, '}') == NULL) {
        fprintf(stderr, "⚠️ [CMD] Invalid JSON ignored: %s\n", buffer);
        return;
    }

    bool config_changed = false;
    char response[128] = {0};
    const char* p = nullptr; // 改为 const char*


    // (1) set_conf
    if ((p = strstr(buffer, "\"set_conf\"")) && (p = strstr(buffer, "\"val\":"))) {
        float val = atof(p + 6);
        if (val > 0.0 && val <= 1.0) {
            g_conf_threshold = val;
            config_changed = true;
            fprintf(stderr, "⚙️ [CMD] Conf set to %.2f\n", g_conf_threshold);
            snprintf(response, sizeof(response), "{\"ack\":\"set_conf\",\"val\":%.2f}\r\n", val);
        }
    }

    // (2) [补全] set_nms
    else if ((p = strstr(buffer, "\"set_nms\"")) && (p = strstr(buffer, "\"val\":"))) {
        float val = atof(p + 6);
        if (val > 0.0 && val <= 1.0) {
            g_nms_threshold = val;
            config_changed = true;
            fprintf(stderr, "⚙️ [CMD] NMS set to %.2f\n", g_nms_threshold);
            snprintf(response, sizeof(response), "{\"ack\":\"set_nms\",\"val\":%.2f}\r\n", val);
        }
    }

    // (3) set_fps
    else if ((p = strstr(buffer, "\"set_fps\"")) && (p = strstr(buffer, "\"val\":"))) {
        int val = atoi(p + 6);
        if (val >= 1 && val <= 60) {
            g_target_fps = val;
            config_changed = true;
            fprintf(stderr, "⚙️ [CMD] FPS set to %d\n", g_target_fps);
            snprintf(response, sizeof(response), "{\"ack\":\"set_fps\",\"val\":%d}\r\n", val);
        }
    }

    // (4) stop/start
    else if ((p = strstr(buffer, "\"stop\"")) && (p = strstr(buffer, "\"val\":"))) {
        int val = atoi(p + 6);
        g_is_inference_paused = (val == 1);
        fprintf(stderr, "⚙️ [CMD] Inference %s\n", g_is_inference_paused ? "PAUSED" : "RUNNING");
        snprintf(response, sizeof(response), "{\"ack\":\"stop\",\"val\":%d}\r\n", val);
    }

    // (5) reboot
    else if (strstr(buffer, "\"cmd\":\"reboot\"")) {
        const char* msg = "{\"ack\":\"rebooting\"}\r\n";
        send(client_sock, msg, strlen(msg), MSG_NOSIGNAL);
        fprintf(stderr, "⚠️ [CMD] Rebooting...\n");
        system("sync; reboot");
    }

    // (6) ping
    else if (strstr(buffer, "\"cmd\":\"ping\"")) {
        snprintf(response, sizeof(response), "{\"ack\":\"pong\",\"conf\":%.2f,\"nms\":%.2f,\"fps\":%d}\r\n",
                 g_conf_threshold, g_nms_threshold, g_target_fps);
    }

    // 3. 发送回应 (如果有)
    if (strlen(response) > 0) {
        send(client_sock, response, strlen(response), MSG_NOSIGNAL);
    }

    // 4. 保存配置
    if (config_changed) {
        save_config();
    }
}


int create_tcp_server_robust(int port) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1; setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = INADDR_ANY;
    serv_addr.sin_port = htons(port);

    // 3. [功能 1] 绑定重试循环 (防止端口僵尸)
    int retry = 0;
    while (bind(sockfd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        fprintf(stderr, "⚠️ [Net] Bind %d failed (Try %d/10): %s\n", port, retry + 1, strerror(errno));
        if (++retry >= 10) {
            fprintf(stderr, "❌ [Net] Fatal: Port %d is stuck.\n", port);
            close(sockfd);
            return -1;
        }
        sleep(1); // 等待1秒让系统释放端口
    }

    if (listen(sockfd, 5) < 0) {
        perror("❌ [Net] Listen failed");
        close(sockfd);
        return -1;
    }

    // 设置为非阻塞模式，防止 accept 卡住主循环
    int flags = fcntl(sockfd, F_GETFL, 0);
    fcntl(sockfd, F_SETFL, flags | O_NONBLOCK);

    return sockfd;
}


// [新增] 封装打开 FFmpeg 管道的函数
FILE* open_ffmpeg_pipe(int mode, int width, int height, int fps, const char* target_ip) {
    char ffmpeg_cmd[512];
    if (mode == 1) {
        sprintf(ffmpeg_cmd,
            "/usr/bin/ffmpeg -y -f rawvideo -vcodec rawvideo -pix_fmt bgr24 -s %dx%d -r %d -i - "
            "-c:v libx264 -pix_fmt yuv420p -preset ultrafast -tune zerolatency "
            "-profile:v baseline -b:v 400k -maxrate 400k -bufsize 800k -g 5 "
            "-vf scale=320:240 -f mpegts \"udp://%s:1234?pkt_size=1316\"",
            width, height, fps, target_ip);
    } else if (mode == 2) {
        sprintf(ffmpeg_cmd,
            "/usr/bin/ffmpeg -y -f rawvideo -vcodec rawvideo -pix_fmt bgr24 -s %dx%d -r %d -i - "
            "-c:v libx264 -pix_fmt yuv420p -preset ultrafast -tune zerolatency "
            "-profile:v baseline -b:v 1500k -maxrate 2000k -bufsize 100k -g 5 -crf 24 "
            "-f mpegts -loglevel error pipe:1",
            width, height, fps);
    } else if (mode == 3) {
        // Mode 3: RNDIS
        // 注意：这里加上了 -re (Read at native frame rate) 防止空跑时 CPU 占用过高
        // 但为了低延迟通常不加 -re，依靠 fwrite 的速度控制
        sprintf(ffmpeg_cmd,
            "/usr/bin/ffmpeg -y -f rawvideo -vcodec rawvideo -pix_fmt bgr24 -s %dx%d -r %d -i - "
            "-c:v libx264 -pix_fmt yuv420p "
            "-preset ultrafast -tune zerolatency "
            "-profile:v baseline -level 3.0 "
            "-b:v 1500k -maxrate 2000k -bufsize 100k -g 5 -crf 24 "
            "-f mpegts -loglevel error "
            "\"tcp://0.0.0.0:%d?listen=1\"", // listen=1 会等待连接
            width, height, fps, PORT_VIDEO);
    }

    fprintf(stderr, "🎥 [Video] Opening Pipe...\n");
    return popen(ffmpeg_cmd, "w");
}

// OTA 升级线程 (Port 9000) - 支持 Tar 包批量更新
void* ota_server_thread(void* arg) {
    int server_fd = create_tcp_server_robust(PORT_OTA);
    if (server_fd < 0) {
        fprintf(stderr, "❌ [OTA] Failed to start OTA server on port %d\n", PORT_OTA);
        return NULL;
    }
    fprintf(stderr, "📦 [OTA] Server listening on port %d\n", PORT_OTA);

    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);

    while (true) {
        // 轮询 Accept
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        fprintf(stderr, "\n🚀 [OTA] Client connected! Starting firmware update...\n");
        is_ota_updating = true; // 1. 暂停推理

        // 2. 准备接收路径
        const char* tar_path = "/tmp/update.tar";
        FILE* fp = fopen(tar_path, "wb");
        if (!fp) {
            fprintf(stderr, "❌ [OTA] Failed to open tmp file\n");
            close(client_fd);
            is_ota_updating = false;
            continue;
        }

        // 3. 发送握手
        const char* msg = "READY";
        send(client_fd, msg, strlen(msg), 0);

        // 切换为阻塞模式接收数据
        int flags = fcntl(client_fd, F_GETFL, 0);
        fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK);

        // 4. 接收数据
        char buffer[4096];
        int bytes_read;
        size_t total_received = 0;
        while ((bytes_read = recv(client_fd, buffer, sizeof(buffer), 0)) > 0) {
            fwrite(buffer, 1, bytes_read, fp);
            total_received += bytes_read;
            if (total_received % (1024*1024) == 0) fprintf(stderr, ".");
        }
        fclose(fp);
        close(client_fd);
        fprintf(stderr, "\n✅ [OTA] Package received. Size: %zu bytes.\n", total_received);

        // 5. 解包与部署 (Unpack & Deploy)
        if (total_received > 0) {
            fprintf(stderr, "📦 [OTA] Unpacking...\n");

            // 清理旧解压目录
            system("rm -rf /tmp/ota_extract && mkdir -p /tmp/ota_extract");

            // 解压 tar 包
            char cmd[256];
            snprintf(cmd, sizeof(cmd), "tar -xvf %s -C /tmp/ota_extract", tar_path);
            int ret = system(cmd);

            if (ret == 0) {
                fprintf(stderr, "🔄 [OTA] Installing...\n");

                // 覆盖文件 (使用 cp -rf 强制覆盖 /root/ 下对应文件)
                // 注意：正在运行的程序 binary 可以被 mv 替换，或者 cp 强写(可能busy)，建议 mv
                // 这里我们简单粗暴：把解压出来的所有文件移动到 /root/
                // 假设 tar 包里没有目录结构，只有文件
                ret = system("mv -f /tmp/ota_extract/* /root/");

                if (ret == 0) {
                    // 重新赋予可执行权限
                    system("chmod +x /root/yolov5_main");

                    fprintf(stderr, "🎉 [OTA] Success! Rebooting in 3 seconds...\n");
                    std::this_thread::sleep_for(std::chrono::seconds(3));
                    system("reboot");
                } else {
                     fprintf(stderr, "❌ [OTA] Install (Move) failed. Ret: %d\n", ret);
                     is_ota_updating = false;
                }
            } else {
                fprintf(stderr, "❌ [OTA] Unpack failed (Tar error). Ret: %d\n", ret);
                is_ota_updating = false;
            }
        } else {
             is_ota_updating = false;
        }
    }
    return NULL;
}
