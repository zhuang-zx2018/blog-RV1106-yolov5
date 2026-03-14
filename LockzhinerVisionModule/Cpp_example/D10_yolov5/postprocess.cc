// Copyright (c) 2021 by Rockchip Electronics Co., Ltd. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "yolov5.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include <set>
#include <vector>

// -------------------------------------------------------------------------
// 全局配置
// -------------------------------------------------------------------------
#define LABEL_NALE_TXT_PATH "./model/lable.txt"
// [新增] 默认 Anchors 文件名
#define ANCHORS_TXT_PATH "anchors_yolov5.txt"

int OBJ_CLASS_NUM = 3;        // 默认值（通过 init_post_process 修改）
int PROP_BOX_SIZE = 5 + OBJ_CLASS_NUM;
static char** labels = nullptr; // 动态分配的标签数组
int obj_class_num = 0;
extern char *lable;

// [修改] 去掉 const，允许运行时修改
// 默认值 (COCO)
int anchor[3][6] = {{10, 13, 16, 30, 33, 23},
                    {30, 61, 62, 45, 59, 119},
                    {116, 90, 156, 198, 373, 326}};

// -------------------------------------------------------------------------
// 辅助函数
// -------------------------------------------------------------------------
inline static int clamp(float val, int min, int max) { return val > min ? (val < max ? val : max) : min; }

// Sigmoid 函数
static float sigmoid(float x) { return 1.0 / (1.0 + expf(-x)); }

// 反量化函数 (INT8 -> Float32)
static float deqnt_affine_to_f32(int8_t qnt, int32_t zp, float scale) {
    return ((float)qnt - (float)zp) * scale;
}

static char *readLine(FILE *fp, char *buffer, int *len) {
    int ch;
    int i = 0;
    size_t buff_len = 0;

    buffer = (char *)malloc(buff_len + 1);
    if (!buffer)
        return NULL; // Out of memory

    while ((ch = fgetc(fp)) != '\n' && ch != EOF)
    {
        buff_len++;
        void *tmp = realloc(buffer, buff_len + 1);
        if (tmp == NULL)
        {
            free(buffer);
            return NULL;
        }
        buffer = (char *)tmp;
        buffer[i] = (char)ch;
        i++;
    }
    buffer[i] = '\0';
    *len = buff_len;

    // Detect end
    if (ch == EOF && (i == 0 || ferror(fp)))
    {
        free(buffer);
        return NULL;
    }
    return buffer;
}

static int readLines(const char *fileName, char *lines[], int max_line)
{
    FILE *file = fopen(fileName, "r");
    char *s;
    int i = 0;
    int n = 0;
    if (file == NULL)
    {
        fprintf(stderr, "Open %s fail!\n", fileName);
        return -1;
    }
    while ((s = readLine(file, s, &n)) != NULL)
    {
        lines[i++] = s;
        if (i >= max_line)
            break;
    }
    fclose(file);
    return i;
}

static int loadLabelName(const char *locationFilename, char *label[])
{
    fprintf(stderr, "load label %s\n", locationFilename);
    readLines(locationFilename, label, OBJ_CLASS_NUM);
    return 0;
}

// [新增] 加载 Anchors 文件函数
// 文件格式示例: 10,13, 16,30, 33,23 ... (可以是多行，也可以是一行，逗号或空格分隔)
static int loadAnchors(const char *locationFilename)
{
    FILE *fp = fopen(locationFilename, "r");
    if (!fp) {
        fprintf(stderr, "⚠️  [PostProcess] Anchor file '%s' not found. Using default anchors.\n", locationFilename);
        return -1;
    }

    fprintf(stderr, "⚓ [PostProcess] Loading anchors from %s\n", locationFilename);

    // 简单的解析逻辑：读取所有整数
    int val;
    int count = 0;
    int temp_anchors[18]; // 3*6 = 18 个值

    // 循环读取文件中的整数，自动跳过逗号和空格
    while (fscanf(fp, "%d%*[, ]", &val) == 1 || fscanf(fp, "%d", &val) == 1) {
        if (count < 18) {
            temp_anchors[count] = val;
            count++;
        }
    }
    fclose(fp);

    if (count != 18) {
        fprintf(stderr, "❌ [PostProcess] Invalid anchor file! Expected 18 numbers, got %d. Using defaults.\n", count);
        return -1;
    }

    // 更新全局 anchor 数组
    int idx = 0;
    for(int i=0; i<3; i++) {
        fprintf(stderr, "   Stride %d: ", (int)pow(2, i+3)); // 8, 16, 32
        for(int j=0; j<6; j++) {
            anchor[i][j] = temp_anchors[idx++];
            fprintf(stderr, "%d ", anchor[i][j]);
        }
        fprintf(stderr, "\n");
    }
    return 0;
}

static float CalculateOverlap(float xmin0, float ymin0, float xmax0, float ymax0, float xmin1, float ymin1, float xmax1, float ymax1)
{
    float w = fmax(0.f, fmin(xmax0, xmax1) - fmax(xmin0, xmin1) + 1.0);
    float h = fmax(0.f, fmin(ymax0, ymax1) - fmax(ymin0, ymin1) + 1.0);
    float i = w * h;
    float u = (xmax0 - xmin0 + 1.0) * (ymax0 - ymin0 + 1.0) + (xmax1 - xmin1 + 1.0) * (ymax1 - ymin1 + 1.0) - i;
    return u <= 0.f ? 0.f : (i / u);
}

static int nms(int validCount, std::vector<float> &outputLocations, std::vector<int> classIds, std::vector<int> &order, int filterId, float threshold)
{
    for (int i = 0; i < validCount; ++i)
    {
        if (order[i] == -1 || classIds[i] != filterId)
        {
            continue;
        }
        int n = order[i];
        for (int j = i + 1; j < validCount; ++j)
        {
            int m = order[j];
            if (m == -1 || classIds[i] != filterId)
            {
                continue;
            }
            float xmin0 = outputLocations[n * 4 + 0];
            float ymin0 = outputLocations[n * 4 + 1];
            float xmax0 = outputLocations[n * 4 + 0] + outputLocations[n * 4 + 2];
            float ymax0 = outputLocations[n * 4 + 1] + outputLocations[n * 4 + 3];

            float xmin1 = outputLocations[m * 4 + 0];
            float ymin1 = outputLocations[m * 4 + 1];
            float xmax1 = outputLocations[m * 4 + 0] + outputLocations[m * 4 + 2];
            float ymax1 = outputLocations[m * 4 + 1] + outputLocations[m * 4 + 3];

            float iou = CalculateOverlap(xmin0, ymin0, xmax0, ymax0, xmin1, ymin1, xmax1, ymax1);

            if (iou > threshold)
            {
                order[j] = -1;
            }
        }
    }
    return 0;
}

static int quick_sort_indice_inverse(std::vector<float> &input, int left, int right, std::vector<int> &indices)
{
    float key;
    int key_index;
    int low = left;
    int high = right;
    if (left < right)
    {
        key_index = indices[left];
        key = input[left];
        while (low < high)
        {
            while (low < high && input[high] <= key)
            {
                high--;
            }
            input[low] = input[high];
            indices[low] = indices[high];
            while (low < high && input[low] >= key)
            {
                low++;
            }
            input[high] = input[low];
            indices[high] = indices[low];
        }
        input[low] = key;
        indices[low] = key_index;
        quick_sort_indice_inverse(input, left, low - 1, indices);
        quick_sort_indice_inverse(input, low + 1, right, indices);
    }
    return low;
}

static float unsigmoid(float y) { return -1.0 * logf((1.0 / y) - 1.0); }

inline static int32_t __clip(float val, float min, float max)
{
    float f = val <= min ? min : (val >= max ? max : val);
    return f;
}

static int8_t qnt_f32_to_affine(float f32, int32_t zp, float scale)
{
    float dst_val = (f32 / scale) + zp;
    int8_t res = (int8_t)__clip(dst_val, -128, 127);
    return res;
}



static int process_i8(int8_t *input, int *anchor, int grid_h, int grid_w, int height, int width, int stride,
                      std::vector<float> &boxes, std::vector<float> &objProbs, std::vector<int> &classId, float threshold,
                      int32_t zp, float scale)
{
    int validCount = 0;
    int grid_len = grid_h * grid_w;
    int8_t thres_i8 = qnt_f32_to_affine(threshold, zp, scale);
    for (int a = 0; a < 3; a++)
    {
        for (int i = 0; i < grid_h; i++)
        {
            for (int j = 0; j < grid_w; j++)
            {
                int8_t box_confidence = input[(PROP_BOX_SIZE * a + 4) * grid_len + i * grid_w + j];
                if (box_confidence >= thres_i8)
                {
                    int offset = (PROP_BOX_SIZE * a) * grid_len + i * grid_w + j;
                    int8_t *in_ptr = input + offset;
                    float box_x = (deqnt_affine_to_f32(*in_ptr, zp, scale)) * 2.0 - 0.5;
                    float box_y = (deqnt_affine_to_f32(in_ptr[grid_len], zp, scale)) * 2.0 - 0.5;
                    float box_w = (deqnt_affine_to_f32(in_ptr[2 * grid_len], zp, scale)) * 2.0;
                    float box_h = (deqnt_affine_to_f32(in_ptr[3 * grid_len], zp, scale)) * 2.0;
                    box_x = (box_x + j) * (float)stride;
                    box_y = (box_y + i) * (float)stride;
                    box_w = box_w * box_w * (float)anchor[a * 2];
                    box_h = box_h * box_h * (float)anchor[a * 2 + 1];
                    box_x -= (box_w / 2.0);
                    box_y -= (box_h / 2.0);

                    int8_t maxClassProbs = in_ptr[5 * grid_len];
                    int maxClassId = 0;
                    for (int k = 1; k < OBJ_CLASS_NUM; ++k)
                    {
                        int8_t prob = in_ptr[(5 + k) * grid_len];
                        if (prob > maxClassProbs)
                        {
                            maxClassId = k;
                            maxClassProbs = prob;
                        }
                    }
                    if (maxClassProbs > thres_i8)
                    {
                        objProbs.push_back((deqnt_affine_to_f32(maxClassProbs, zp, scale)) * (deqnt_affine_to_f32(box_confidence, zp, scale)));
                        classId.push_back(maxClassId);
                        validCount++;
                        boxes.push_back(box_x);
                        boxes.push_back(box_y);
                        boxes.push_back(box_w);
                        boxes.push_back(box_h);
                    }
                }
            }
        }
    }
    return validCount;
}
// [最终修复版] 适配 dims=[1, 3, 80, 80, 8] 的内存布局
// 核心逻辑：先遍历 Anchor，再遍历 H 和 W (Anchor-Major)
static int process_i8_rv1106(int8_t *input, int *anchor, int grid_h, int grid_w, int height, int width, int stride,
                             std::vector<float> &boxes, std::vector<float> &boxScores, std::vector<int> &classId,
                             float threshold, int32_t zp, float scale)
{
    int validCount = 0;
    int anchor_per_branch = 3;
    int channels = 5 + OBJ_CLASS_NUM; // 5 + 3 = 8

    // 计算每个 Anchor 分支的数据块大小 (Grid_H * Grid_W * Channels)
    // 例如 80x80x8 = 51200 字节
    int area = grid_h * grid_w;
    int anchor_area = area * channels;

    // [关键循环顺序] 1. Anchor -> 2. Grid_H -> 3. Grid_W
    for (int a = 0; a < anchor_per_branch; a++)
    {
        // 指向当前 Anchor 的数据块起始位置
        int8_t *anchor_data_base = input + a * anchor_area;
        for (int h = 0; h < grid_h; h++)
        {
            for (int w = 0; w < grid_w; w++)
            {
                // 计算当前像素在当前 Anchor 块中的偏移
                // 布局是 [H, W, C]
                int offset = (h * grid_w + w) * channels;
                int8_t *ptr = anchor_data_base + offset;

                // --- 解析数据 ---

                // 1. 读取 Objectness (索引 4)
                int8_t obj_conf_i8 = ptr[4];

                // 快速过滤背景 (剪枝)
                if (obj_conf_i8 < zp - 20) continue;

                float obj_conf = sigmoid(deqnt_affine_to_f32(obj_conf_i8, zp, scale));
                if (obj_conf < threshold) continue;

                // 2. 读取类别 (索引 5 ~ 7)
                int8_t maxClassVal = -128;
                int maxClassId = -1;
                for (int k = 0; k < OBJ_CLASS_NUM; ++k) {
                    int8_t cls_val = ptr[5 + k];
                    if (cls_val > maxClassVal) {
                        maxClassVal = cls_val;
                        maxClassId = k;
                    }
                }

                float class_prob = sigmoid(deqnt_affine_to_f32(maxClassVal, zp, scale));
                float final_score = obj_conf * class_prob;

                // 3. 最终阈值判断
                if (final_score > threshold) {
                    // 解析坐标 (索引 0~3)
                    float x_raw = deqnt_affine_to_f32(ptr[0], zp, scale);
                    float y_raw = deqnt_affine_to_f32(ptr[1], zp, scale);
                    float w_raw = deqnt_affine_to_f32(ptr[2], zp, scale);
                    float h_raw = deqnt_affine_to_f32(ptr[3], zp, scale);

                    // 坐标解码
                    float box_x = (sigmoid(x_raw) * 2.0 - 0.5 + w) * stride;
                    float box_y = (sigmoid(y_raw) * 2.0 - 0.5 + h) * stride;
                    float box_w = pow(sigmoid(w_raw) * 2.0, 2) * anchor[a * 2];
                    float box_h = pow(sigmoid(h_raw) * 2.0, 2) * anchor[a * 2 + 1];

                    box_x -= (box_w / 2.0);
                    box_y -= (box_h / 2.0);

                    boxes.push_back(box_x);
                    boxes.push_back(box_y);
                    boxes.push_back(box_w);
                    boxes.push_back(box_h);
                    boxScores.push_back(final_score);
                    classId.push_back(maxClassId);
                    validCount++;
                }
            }
        }
    }
    return validCount;
}
//static int process_i8_rv1106(int8_t *input, int *anchor, int grid_h, int grid_w, int height, int width, int stride,
//                      std::vector<float> &boxes, std::vector<float> &boxScores, std::vector<int> &classId, float threshold,
//                      int32_t zp, float scale) {
//    int validCount = 0;
//    int8_t thres_i8 = qnt_f32_to_affine(threshold, zp, scale);
//
//    int anchor_per_branch = 3;
//    int align_c = PROP_BOX_SIZE * anchor_per_branch;
//
//    for (int h = 0; h < grid_h; h++) {
//        for (int w = 0; w < grid_w; w++) {
//            for (int a = 0; a < anchor_per_branch; a++) {
//                int hw_offset = h * grid_w * align_c + w * align_c + a * PROP_BOX_SIZE;
//                int8_t *hw_ptr = input + hw_offset;
//                int8_t box_confidence = hw_ptr[4];
//
//                if (box_confidence >= thres_i8) {
//                    int8_t maxClassProbs = hw_ptr[5];
//                    int maxClassId = 0;
//                    for (int k = 1; k < OBJ_CLASS_NUM; ++k) {
//                        int8_t prob = hw_ptr[5 + k];
//                        if (prob > maxClassProbs) {
//                            maxClassId = k;
//                            maxClassProbs = prob;
//                        }
//                    }
//
//                    float box_conf_f32 = deqnt_affine_to_f32(box_confidence, zp, scale);
//                    float class_prob_f32 = deqnt_affine_to_f32(maxClassProbs, zp, scale);
//                    float limit_score = box_conf_f32 * class_prob_f32;
//
//                    if (limit_score > threshold) {
//                        float box_x, box_y, box_w, box_h;
//
//                        box_x = deqnt_affine_to_f32(hw_ptr[0], zp, scale) * 2.0 - 0.5;
//                        box_y = deqnt_affine_to_f32(hw_ptr[1], zp, scale) * 2.0 - 0.5;
//                        box_w = deqnt_affine_to_f32(hw_ptr[2], zp, scale) * 2.0;
//                        box_h = deqnt_affine_to_f32(hw_ptr[3], zp, scale) * 2.0;
//                        box_w = box_w * box_w;
//                        box_h = box_h * box_h;
//
//
//                        box_x = (box_x + w) * (float)stride;
//                        box_y = (box_y + h) * (float)stride;
//                        box_w *= (float)anchor[a * 2];
//                        box_h *= (float)anchor[a * 2 + 1];
//
//                        box_x -= (box_w / 2.0);
//                        box_y -= (box_h / 2.0);
//
//                        boxes.push_back(box_x);
//                        boxes.push_back(box_y);
//                        boxes.push_back(box_w);
//                        boxes.push_back(box_h);
//                        boxScores.push_back(limit_score);
//                        classId.push_back(maxClassId);
//                        validCount++;
//                    }
//                }
//            }
//        }
//    }
//    return validCount;
//}

static int process_fp32(float *input, int *anchor, int grid_h, int grid_w, int height, int width, int stride,
                        std::vector<float> &boxes, std::vector<float> &objProbs, std::vector<int> &classId, float threshold)
{
    int validCount = 0;
    int grid_len = grid_h * grid_w;

    for (int a = 0; a < 3; a++)
    {
        for (int i = 0; i < grid_h; i++)
        {
            for (int j = 0; j < grid_w; j++)
            {
                float box_confidence = input[(PROP_BOX_SIZE * a + 4) * grid_len + i * grid_w + j];
                if (box_confidence >= threshold)
                {
                    int offset = (PROP_BOX_SIZE * a) * grid_len + i * grid_w + j;
                    float *in_ptr = input + offset;
                    float box_x = *in_ptr * 2.0 - 0.5;
                    float box_y = in_ptr[grid_len] * 2.0 - 0.5;
                    float box_w = in_ptr[2 * grid_len] * 2.0;
                    float box_h = in_ptr[3 * grid_len] * 2.0;
                    box_x = (box_x + j) * (float)stride;
                    box_y = (box_y + i) * (float)stride;
                    box_w = box_w * box_w * (float)anchor[a * 2];
                    box_h = box_h * box_h * (float)anchor[a * 2 + 1];
                    box_x -= (box_w / 2.0);
                    box_y -= (box_h / 2.0);

                    float maxClassProbs = in_ptr[5 * grid_len];
                    int maxClassId = 0;
                    for (int k = 1; k < OBJ_CLASS_NUM; ++k)
                    {
                        float prob = in_ptr[(5 + k) * grid_len];
                        if (prob > maxClassProbs)
                        {
                            maxClassId = k;
                            maxClassProbs = prob;
                        }
                    }
                    if (maxClassProbs > threshold)
                    {
                        objProbs.push_back(maxClassProbs * box_confidence);
                        classId.push_back(maxClassId);
                        validCount++;
                        boxes.push_back(box_x);
                        boxes.push_back(box_y);
                        boxes.push_back(box_w);
                        boxes.push_back(box_h);
                    }
                }
            }
        }
    }
    return validCount;
}

int post_process(rknn_app_context_t *app_ctx, void *outputs,  float conf_threshold, float nms_threshold, object_detect_result_list *od_results)
{
    rknn_tensor_mem **_outputs = (rknn_tensor_mem **)outputs;
    std::vector<float> filterBoxes;
    std::vector<float> objProbs;
    std::vector<int> classId;
    int validCount = 0;
    int stride = 0;
    int grid_h = 0;
    int grid_w = 0;
    int model_in_w = app_ctx->model_width;
    int model_in_h = app_ctx->model_height;

    // memset 和 loop 逻辑保持不变...
    memset(od_results, 0, sizeof(object_detect_result_list));

    for (int i = 0; i < 3; i++)
    {
        // 根据日志，dims[2] 是 H, dims[3] 是 W (针对 dims=[1, 3, 80, 80, 8])
        // 注意：这里一定要看你的 Log，如果是 [1, 80, 80, 3, 8] 这种怪异格式就要改
        // 但按标准 [1, 3, 80, 80, 8] 来说，dims[2]=80 (H), dims[3]=80 (W) 是对的
        grid_h = app_ctx->output_attrs[i].dims[2];
        grid_w = app_ctx->output_attrs[i].dims[3];

        stride = model_in_h / grid_h;
        //RV1106 only support i8
        if (app_ctx->is_quant) {
            validCount += process_i8_rv1106((int8_t *)(_outputs[i]->virt_addr),
                                            (int *)anchor[i],
                                            grid_h, grid_w,
                                            model_in_h, model_in_w,
                                            stride,
                                            filterBoxes, objProbs, classId,
                                            conf_threshold,
                                            app_ctx->output_attrs[i].zp,
                                            app_ctx->output_attrs[i].scale);
        }
    }

    // no object detect
    if (validCount <= 0)
    {
        return 0;
    }
    std::vector<int> indexArray;
    for (int i = 0; i < validCount; ++i)
    {
        indexArray.push_back(i);
    }
    quick_sort_indice_inverse(objProbs, 0, validCount - 1, indexArray);

    std::set<int> class_set(std::begin(classId), std::end(classId));

    for (auto c : class_set)
    {
        nms(validCount, filterBoxes, classId, indexArray, c, nms_threshold);
    }

    int last_count = 0;
    od_results->count = 0;

    /* box valid detect target */
    for (int i = 0; i < validCount; ++i)
    {
        if (indexArray[i] == -1 || last_count >= OBJ_NUMB_MAX_SIZE)
        {
            continue;
        }
        int n = indexArray[i];

        float x1 = filterBoxes[n * 4 + 0] ;
        float y1 = filterBoxes[n * 4 + 1] ;
        float x2 = x1 + filterBoxes[n * 4 + 2];
        float y2 = y1 + filterBoxes[n * 4 + 3];
        int id = classId[n];
        float obj_conf = objProbs[i];

        od_results->results[last_count].box.left =      (int)(clamp(x1, 0, model_in_w));
        od_results->results[last_count].box.top =       (int)(clamp(y1, 0, model_in_h));
        od_results->results[last_count].box.right =     (int)(clamp(x2, 0, model_in_w));
        od_results->results[last_count].box.bottom =    (int)(clamp(y2, 0, model_in_h));
        od_results->results[last_count].prop = obj_conf;
        od_results->results[last_count].cls_id = id;
        last_count++;
    }
    od_results->count = last_count;
    return 0;
}

// int post_process(rknn_app_context_t *app_ctx, void *outputs, float conf_threshold, float nms_threshold, object_detect_result_list *od_results)
// {
//     rknn_tensor_mem **_outputs = (rknn_tensor_mem **)outputs;
//     std::vector<float> filterBoxes;
//     std::vector<float> objProbs;
//     std::vector<int> classId;
//     int validCount = 0;
//     int stride = 0;
//     int grid_h = 0;
//     int grid_w = 0;
//     int model_in_w = app_ctx->model_width;
//     int model_in_h = app_ctx->model_height;
//     printf("post process start\n");
//     memset(od_results, 0, sizeof(object_detect_result_list));

//     for (int i = 0; i < 3; i++)
//     {
//         grid_h = app_ctx->output_attrs[i].dims[2];
//         grid_w = app_ctx->output_attrs[i].dims[1];
//         stride = model_in_h / grid_h;
//         // RV1106 only support i8
//         if (app_ctx->is_quant) {
//             validCount += process_i8_rv1106((int8_t *)(_outputs[i]->virt_addr), (int *)anchor[i], grid_h, grid_w, model_in_h, model_in_w, stride, filterBoxes, objProbs,
//                                      classId, conf_threshold, app_ctx->output_attrs[i].zp, app_ctx->output_attrs[i].scale);
//         }
//         // 如果需要支持fp32版本，请取消下面注释并实现process_fp32函数
//         /*
//         else {
//             validCount += process_fp32((float *)(_outputs[i]->virt_addr), (int *)anchor[i], grid_h, grid_w, model_in_h, model_in_w, stride, filterBoxes, objProbs,
//                                        classId, conf_threshold);
//         }
//         */
//     }

//     // no object detect
//     if (validCount <= 0)
//     {
//         return 0;
//     }
//     std::vector<int> indexArray;
//     for (int i = 0; i < validCount; ++i)
//     {
//         indexArray.push_back(i);
//     }
//     quick_sort_indice_inverse(objProbs, 0, validCount - 1, indexArray);

//     std::set<int> class_set(std::begin(classId), std::end(classId));

//     for (auto c : class_set)
//     {
//         nms(validCount, filterBoxes, classId, indexArray, c, nms_threshold);
//     }

//     int last_count = 0;
//     od_results->count = 0;

//     /* box valid detect target */
//     for (int i = 0; i < validCount; ++i)
//     {
//         if (indexArray[i] == -1 || last_count >= OBJ_NUMB_MAX_SIZE)
//         {
//             continue;
//         }
//         int n = indexArray[i];

//         float x1 = filterBoxes[n * 4 + 0];
//         float y1 = filterBoxes[n * 4 + 1];
//         float x2 = x1 + filterBoxes[n * 4 + 2];
//         float y2 = y1 + filterBoxes[n * 4 + 3];
//         int id = classId[n];
//         float obj_conf = objProbs[i];

//         od_results->results[last_count].box.left = (int)(clamp(x1, 0, model_in_w));
//         od_results->results[last_count].box.top = (int)(clamp(y1, 0, model_in_h));
//         od_results->results[last_count].box.right = (int)(clamp(x2, 0, model_in_w));
//         od_results->results[last_count].box.bottom = (int)(clamp(y2, 0, model_in_h));
//         od_results->results[last_count].prop = obj_conf;
//         od_results->results[last_count].cls_id = id;
//         last_count++;
//     }
//     od_results->count = last_count;
//     return 0;
// }

int init_post_process()
{
    OBJ_CLASS_NUM = obj_class_num;
    PROP_BOX_SIZE = 5 + OBJ_CLASS_NUM;

    // 释放旧内存
    if (labels != nullptr) {
        deinit_post_process();
    }

    // 1. 加载 Label
    labels = new char*[OBJ_CLASS_NUM];
    int ret = loadLabelName(lable, labels);
    if (ret < 0) {
        fprintf(stderr, "Load label %s failed!\n", lable);
        return -1;
    }

    // 2. [新增] 尝试加载 Anchor，如果文件存在则覆盖默认值
    // 这里假设 anchors_yolov5.txt 在当前运行目录下 (由 OTA 部署到 /root/)
    loadAnchors(ANCHORS_TXT_PATH);

    return 0;
}

char *coco_cls_to_name(int cls_id)
{
    static char null_str[] = "null";
    if (cls_id >= OBJ_CLASS_NUM) return null_str;
    if (labels[cls_id]) return labels[cls_id];
    return null_str;
}

void deinit_post_process()
{
    for (int i = 0; i < OBJ_CLASS_NUM; i++) {
        if (labels[i] != nullptr) {
            free(labels[i]);
            labels[i] = nullptr;
        }
    }
    if (labels != nullptr) {
        delete[] labels;
        labels = nullptr;
    }
}
