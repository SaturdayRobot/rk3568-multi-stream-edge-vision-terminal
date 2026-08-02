/**
 * @file rknnPool.hpp
 * @brief RKNN模型推理池实现
 * 
 * 该文件实现了RKNN模型的加载、初始化和推理功能，
 * 为目标检测任务提供模型推理支持。
 */

#ifndef _rknnPool_H
#define _rknnPool_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <vector>

#include "rknn_api.h"
#include "inference/postprocess/postprocess.h"
#include "platform/rockchip/rga_preprocessor.h"
#include "platform/rockchip/rknn_bound_input_plan.hpp"
#include "platform/rockchip/rknn_preallocated_outputs.hpp"

/**
 * @brief 从文件中加载数据
 * @param fp 文件指针
 * @param ofst 偏移量
 * @param sz 数据大小
 * @return 加载的数据
 */
static unsigned char *load_data(FILE *fp, size_t ofst, size_t sz);

/**
 * @brief 加载模型文件
 * @param filename 模型文件名
 * @param model_size 模型大小
 * @return 加载的模型数据
 */
static unsigned char *load_model(const char *filename, int *model_size);

/**
 * @class rknn_lite
 * @brief RKNN模型轻量级封装类
 * 
 * 封装了RKNN模型的加载、初始化和推理功能
 * 提供简洁的接口用于目标检测任务
 */
class rknn_lite
{
private:
    rknn_context rkModel = 0;        // RKNN模型上下文
    unsigned char *model_data = nullptr;       // 模型数据
    rknn_sdk_version version;        // RKNN SDK版本
    rknn_input_output_num io_num;    // 输入输出数量
    rknn_tensor_attr *input_attrs = nullptr;   // 输入属性
    rknn_tensor_attr *output_attrs = nullptr;  // 输出属性
    int ret = 0;                     // 返回值
    int channel = 3;                 // 通道数
    int width = 0;                   // 宽度
    int height = 0;                  // 高度
    int class_num = 0;               // 类别数
    int id;                          // 模型ID
    std::string label_path_;        // 标签文件路径（每个模型独立）
    float confidence_threshold_ = 0.40F;
    float nms_threshold_ = 0.50F;
    pipeline::RgaPreprocessor rga_fd_preproc_;  // DMA-FD 直通预处理器(NV12->RGB)
    bool fd_hw_path_ready_ = false;  // FD硬件直通链路是否就绪（严格硬件模式）
    rknn_core_mask core_mask_ = RKNN_NPU_CORE_AUTO; // 当前 NPU 核心掩码
    rknn_tensor_mem* input_mem_ = nullptr;      // RKNN 分配、RGA/NPU 共享的输入 DMA-BUF
    rknn_tensor_attr bound_input_attr_{};       // rknn_set_io_mem 实际绑定的外部输入属性
    rknn_tensor_attr native_input_attr_{};      // NPU 原生输入属性（用于诊断/约束检查）
    utils::RknnPreallocatedOutputs output_buffers_; // outputs_get 调用方固定输出缓冲
    Yolov8PostprocessWorkspace postprocess_workspace_; // 模型级固定后处理工作区
    int input_wstride_ = 0;                     // RGB 输入像素步长（不是字节数）
    int input_hstride_ = 0;
    bool zero_copy_input_ready_ = false;
    bool prepared_input_ready_ = false;
    float prepared_scale_w_ = 1.0F;
    float prepared_scale_h_ = 1.0F;
    float prepared_pad_x_ = 0.0F;
    float prepared_pad_y_ = 0.0F;
    bool fd_padding_valid_ = false;
    int fd_last_resized_w_ = 0;
    int fd_last_resized_h_ = 0;
    int fd_last_offset_x_ = 0;
    int fd_last_offset_y_ = 0;

    bool initializeBoundInput();
    bool validateOutputLayout() const;

public:
    // 启动期 warm-up：使用 initializeBoundInput() 写入的固定 114 输入，验证
    // rknn_run + 预分配输出 get/release 契约，不走旧 Mat/rknn_inputs_set 路径。
    int warmUp(std::mutex* npu_mutex = nullptr);

    // 两阶段 FD 推理：先完成所有模型的 RGA 读取，再释放源帧，最后串行运行 NPU。
    int prepareFromFd(int src_fd, int src_width, int src_height,
                      int src_stride, int src_height_stride,
                      size_t src_buffer_size,
                      pipeline::RgaPixelFormat src_format = pipeline::RgaPixelFormat::NV12,
                      int rotation = 0,
                      pipeline::RgaColorSpace color_space = pipeline::RgaColorSpace::Bt709Limited);
    int inferPrepared(detect_result_group_t &detect_result_group,
                      std::mutex* npu_mutex = nullptr);

    /**
     * @brief 动态切换 NPU 核心掩码
     * @param mask 新的核心掩码（如 RKNN_NPU_CORE_0）
     * @return true 切换成功
     *
     * 由热管理器在温度变化时调用，实现动态降级/恢复。
     */
    bool setCoreMask(rknn_core_mask mask);

    /**
     * @brief 获取当前核心掩码
     */
    rknn_core_mask getCoreMask() const { return core_mask_; }

    /**
     * @brief 检查模型是否初始化成功
     * @return true 模型可用于推理
     *
     * rknn_init 失败时 input_attrs 会被设为 nullptr，
     * 此方法供上层（如 InferenceService）在构造后验证有效性。
     */
    bool isValid() const {
        return rkModel != 0 && input_attrs != nullptr && output_attrs != nullptr &&
               zero_copy_input_ready_ && input_mem_ != nullptr &&
               output_buffers_.valid() && postprocess_workspace_.validFor(class_num);
    }
    bool supportsFdInput() const { return isValid() && fd_hw_path_ready_ && zero_copy_input_ready_; }
    bool copyTensorAttributes(std::vector<rknn_tensor_attr>& input,
                              std::vector<rknn_tensor_attr>& output) const {
        if (!isValid() || io_num.n_input == 0 || io_num.n_output == 0) return false;
        input.assign(input_attrs, input_attrs + io_num.n_input);
        output.assign(output_attrs, output_attrs + io_num.n_output);
        return true;
    }

    /**
     * @brief 构造函数
     * @param dst 模型路径
     * @param n 预留参数
     * @param class_num 类别数
     * @param id 模型ID
     * @param core_mask NPU 核心掩码（默认 AUTO）
     * @param label_path 标签文件路径（空字符串则使用默认路径）
     */
    rknn_lite(char *dst, int n, int class_num, int id,
              rknn_core_mask core_mask = RKNN_NPU_CORE_AUTO,
              const std::string& label_path = "",
              float confidence_threshold = 0.40F,
              float nms_threshold = 0.50F);
    
    /**
     * @brief 析构函数
     */
    ~rknn_lite();
};

/**
 * @brief 构造函数实现->实例的初始化
 * @param model_name 模型文件名
 * @param n 预留参数
 * @param class_num 类别数
 * @param id 模型ID
 */
rknn_lite::rknn_lite(char *model_name, int n, int class_num, int id,
                    rknn_core_mask core_mask, const std::string& label_path,
                    float confidence_threshold, float nms_threshold)
{
    (void)n; // 预留参数，当前版本未使用
    // 1：初始化类别数、模型ID 和标签路径
    this->class_num = class_num;
    this->id = id;
    this->core_mask_ = core_mask;
    this->label_path_ = label_path;
    this->confidence_threshold_ = std::clamp(confidence_threshold, 0.05F, 0.95F);
    this->nms_threshold_ = std::clamp(nms_threshold, 0.10F, 0.90F);
    // 模型加载入口就在构造函数：load_model -> rknn_init
    /* Create the neural network */
    printf("Loading model id = %d\n", id);
    int model_data_size = 0;
    // 2：加载模型文件数据
    model_data = load_model(model_name, &model_data_size);
    if (!model_data || model_data_size <= 0)
    {
        printf("load_model failed\n");
        return;
    }
    // 3：通过模型文件初始化rknn对象
    ret = rknn_init(&rkModel, model_data, model_data_size, 0, NULL);
    if (ret < 0)
    {
        printf("rknn_init error ret=%d\n", ret);
        // 标记初始化失败，由调用方检查
        input_attrs = nullptr;
        output_attrs = nullptr;
        return;
    }
    // 4：设置 NPU 核心掩码（由调用方指定，支持热管理动态切换）
    // RK3568 为单核 NPU，旧版 runtime 对显式 CORE_0 返回 -13。AUTO 就是该平台
    // 的正确模式，保持 runtime 默认设置即可，不做一次必然失败的控制调用。
    if (core_mask_ != RKNN_NPU_CORE_AUTO)
    {
        ret = rknn_set_core_mask(rkModel, core_mask_);
        if (ret < 0)
        {
            printf("rknn_set_core_mask(%d) error ret=%d, fallback to AUTO\n", core_mask_, ret);
            core_mask_ = RKNN_NPU_CORE_AUTO;
        }
    }

    // 5：查询SDK版本
    ret = rknn_query(rkModel, RKNN_QUERY_SDK_VERSION, &version, sizeof(rknn_sdk_version));
    if (ret < 0)
    {
        printf("rknn_query SDK_VERSION error ret=%d\n", ret);
        // 版本查询失败不致命，继续
    }
    // 获取模型的输入参数
    ret = rknn_query(rkModel, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num));
    if (ret < 0)
    {
        printf("rknn_query IN_OUT_NUM error ret=%d\n", ret);
        input_attrs = nullptr;
        output_attrs = nullptr;
        return;
    }
    if (io_num.n_input != 1 || io_num.n_output == 0)
    {
        fprintf(stderr, "[rknn_lite] model id=%d: unsupported IO count input=%u output=%u\n",
                id, io_num.n_input, io_num.n_output);
        rknn_destroy(rkModel);
        rkModel = 0;
        input_attrs = nullptr;
        output_attrs = nullptr;
        return;
    }

    // 6：查询输入张量属性
    input_attrs = new rknn_tensor_attr[io_num.n_input];
    memset(input_attrs, 0, sizeof(rknn_tensor_attr) * io_num.n_input);
    for (uint32_t i = 0; i < io_num.n_input; i++)//查询每个输入张量的属性
    {
        input_attrs[i].index = i;
        ret = rknn_query(rkModel, RKNN_QUERY_INPUT_ATTR, &(input_attrs[i]), sizeof(rknn_tensor_attr));
        if (ret < 0)
        {
            printf("rknn_query INPUT_ATTR[%d] error ret=%d\n", i, ret);
            delete[] input_attrs;
            input_attrs = nullptr;
            output_attrs = nullptr;
            if (rkModel)
            {
                rknn_destroy(rkModel);
                rkModel = 0;
            }
            return;
        }
    }

    // 7：查询输出张量属性
    output_attrs = new rknn_tensor_attr[io_num.n_output];
    memset(output_attrs, 0, sizeof(rknn_tensor_attr) * io_num.n_output);
    for (uint32_t i = 0; i < io_num.n_output; i++)
    {
        output_attrs[i].index = i;//设置输出张量的索引
        ret = rknn_query(rkModel, RKNN_QUERY_OUTPUT_ATTR, &(output_attrs[i]), sizeof(rknn_tensor_attr));
        if (ret < 0)
        {
            printf("rknn_query OUTPUT_ATTR[%d] error ret=%d\n", i, ret);
            delete[] input_attrs;
            delete[] output_attrs;
            input_attrs = nullptr;
            output_attrs = nullptr;
            if (rkModel)
            {
                rknn_destroy(rkModel);
                rkModel = 0;
            }
            return;
        }
    }

    // 8：输入维度解析
    if (input_attrs[0].n_dims != 4 || input_attrs[0].dims[0] != 1)
    {
        fprintf(stderr, "[rknn_lite] model id=%d: only static batch-1 4D input is supported\n", id);
        delete[] input_attrs;
        delete[] output_attrs;
        input_attrs = nullptr;
        output_attrs = nullptr;
        rknn_destroy(rkModel);
        rkModel = 0;
        return;
    }
    if (input_attrs[0].fmt == RKNN_TENSOR_NCHW)
    {
        channel = input_attrs[0].dims[1];//获取通道数
        height = input_attrs[0].dims[2];//获取高度
        width = input_attrs[0].dims[3];//获取宽度
    }
    else
    {
        height = input_attrs[0].dims[1];//获取高度
        width = input_attrs[0].dims[2];//获取宽度
        channel = input_attrs[0].dims[3];//获取通道数
    }
    if (width <= 0 || height <= 0 || width % 32 != 0 || height % 32 != 0 || channel != 3 ||
        (input_attrs[0].fmt != RKNN_TENSOR_NCHW &&
         input_attrs[0].fmt != RKNN_TENSOR_NHWC))
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: unsupported input shape/format %dx%dx%d fmt=%d\n",
                id, height, width, channel, input_attrs[0].fmt);
        delete[] input_attrs;
        delete[] output_attrs;
        input_attrs = nullptr;
        output_attrs = nullptr;
        rknn_destroy(rkModel);
        rkModel = 0;
        return;
    }
    if (!validateOutputLayout())
    {
        fprintf(stderr, "[rknn_lite] model id=%d: unsupported output tensor layout\n", id);
        delete[] input_attrs;
        delete[] output_attrs;
        input_attrs = nullptr;
        output_attrs = nullptr;
        rknn_destroy(rkModel);
        rkModel = 0;
        return;
    }
    // 第一阶段输出预分配使用 documented rknn_outputs_get(is_prealloc=1)
    // ABI。普通 OUTPUT_ATTR 描述的是后处理消费的 INT8/NCHW 布局；为每个
    // tensor 取 max(size,size_with_stride)，只在模型 context 初始化时申请。
    if (!output_buffers_.initialize(output_attrs, io_num.n_output, false))
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: output preallocation failed count=%u\n",
                id, io_num.n_output);
        delete[] input_attrs;
        delete[] output_attrs;
        input_attrs = nullptr;
        output_attrs = nullptr;
        rknn_destroy(rkModel);
        rkModel = 0;
        return;
    }
    fprintf(stderr,
            "[rknn_lite] model id=%d: preallocated %u outputs in %zu bytes\n",
            id, output_buffers_.count(), output_buffers_.allocationBytes());
    if (!postprocess_workspace_.initialize(
            output_attrs, io_num.n_output, class_num, label_path_))
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: postprocess workspace allocation failed\n",
                id);
        delete[] input_attrs;
        delete[] output_attrs;
        input_attrs = nullptr;
        output_attrs = nullptr;
        rknn_destroy(rkModel);
        rkModel = 0;
        return;
    }
    fprintf(stderr,
            "[rknn_lite] model id=%d: postprocess workspace candidates=%zu\n",
            id, postprocess_workspace_.candidate_capacity);
    // 9：初始化 FD 直通 RGA 预处理器（DMA-BUF NV12/NV16 -> bound RGB input）
    {
        pipeline::RgaPreprocessConfig rga_fd_cfg;
        rga_fd_cfg.use_rga = true;
        rga_fd_cfg.strict_hardware = true;
        rga_fd_cfg.target_width = width;
        rga_fd_cfg.target_height = height;
        rga_fd_cfg.src_format = pipeline::RgaPixelFormat::NV12;
        rga_fd_cfg.dst_format = pipeline::RgaPixelFormat::RGB888;
        rga_fd_preproc_.initialize(rga_fd_cfg);

        // strict_hardware=true 时，RGA不可用就意味着FD路径不可用
        fd_hw_path_ready_ = rga_fd_preproc_.isRgaActive();
        if (!fd_hw_path_ready_)
        {
            fprintf(stderr, "[rknn_lite] model id=%d: FD hardware path is not ready.\n", id);
        }
    }

    // 每个模型必须绑定唯一固定输入 DMA-BUF。失败时模型保持 invalid，
    // 上层启动事务会回滚，禁止稳态退回 rknn_inputs_set 的动态兼容路径。
    zero_copy_input_ready_ = initializeBoundInput();
    fd_hw_path_ready_ = fd_hw_path_ready_ && zero_copy_input_ready_;
    if (!zero_copy_input_ready_)
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: fixed RKNN input binding failed; model invalid.\n",
                id);
    }
}

bool rknn_lite::validateOutputLayout() const
{
    if (!output_attrs || width <= 0 || height <= 0) return false;
    auto is_int8_nchw = [](const rknn_tensor_attr& attr) {
        return attr.type == RKNN_TENSOR_INT8 && attr.fmt == RKNN_TENSOR_NCHW &&
               attr.n_dims == 4 && attr.dims[0] == 1;
    };

    if (io_num.n_output < 6 || io_num.n_output % 3 != 0) return false;
    const uint32_t per_branch = io_num.n_output / 3;
    if (per_branch != 2 && per_branch != 3) return false;
    for (uint32_t branch = 0; branch < 3; ++branch)
    {
        const auto& box = output_attrs[branch * per_branch];
        const auto& score = output_attrs[branch * per_branch + 1];
        if (!is_int8_nchw(box) || !is_int8_nchw(score) || box.dims[1] % 4 != 0 ||
            static_cast<int>(score.dims[1]) < class_num ||
            box.dims[2] != score.dims[2] || box.dims[3] != score.dims[3]) return false;
        if (per_branch == 3)
        {
            const auto& sum = output_attrs[branch * per_branch + 2];
            if (!is_int8_nchw(sum) || sum.dims[1] != 1 ||
                sum.dims[2] != box.dims[2] || sum.dims[3] != box.dims[3]) return false;
        }
    }
    return true;
}

bool rknn_lite::initializeBoundInput()
{
    if (rkModel == 0 || input_attrs == nullptr || io_num.n_input != 1 ||
        width <= 0 || height <= 0 || channel != 3)
    {
        return false;
    }

    memset(&native_input_attr_, 0, sizeof(native_input_attr_));
    native_input_attr_.index = 0;
    const int native_ret = rknn_query(rkModel, RKNN_QUERY_NATIVE_INPUT_ATTR,
                                      &native_input_attr_, sizeof(native_input_attr_));
    if (native_ret < 0)
    {
        // 部分旧版 RK3568 runtime 不支持 native attr 查询；外部 UINT8/NHWC
        // 绑定仍可依据普通 INPUT_ATTR 工作。
        memset(&native_input_attr_, 0, sizeof(native_input_attr_));
    }
    else
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: native input type=%d fmt=%d stride=%ux%u size=%u\n",
                id, native_input_attr_.type, native_input_attr_.fmt,
                native_input_attr_.w_stride, native_input_attr_.h_stride,
                native_input_attr_.size_with_stride);
    }

    utils::RknnBoundInputPlan plan;
    if (!utils::makeRknnBoundInputPlan(
            input_attrs[0], width, height, channel, plan))
    {
        return false;
    }

    bound_input_attr_ = input_attrs[0];
    bound_input_attr_.index = 0;
    bound_input_attr_.type = RKNN_TENSOR_UINT8;
    bound_input_attr_.fmt = RKNN_TENSOR_NHWC;
    bound_input_attr_.pass_through = 0;  // runtime 按模型属性完成必要的量化/布局转换
    input_wstride_ = static_cast<int>(plan.width_stride);
    input_hstride_ = static_cast<int>(plan.height_stride);
    bound_input_attr_.w_stride = plan.width_stride;
    bound_input_attr_.h_stride = plan.height_stride;
    bound_input_attr_.size = plan.logical_bytes;
    bound_input_attr_.size_with_stride = plan.allocation_bytes;

    input_mem_ = rknn_create_mem(rkModel, plan.allocation_bytes);
    if (!input_mem_ || input_mem_->fd < 0 || !input_mem_->virt_addr ||
        input_mem_->size < plan.allocation_bytes)
    {
        if (input_mem_) rknn_destroy_mem(rkModel, input_mem_);
        input_mem_ = nullptr;
        return false;
    }
    // 初始化一次全部可见区和 stride padding；逐帧只覆盖图像内容。
    memset(input_mem_->virt_addr, 114, input_mem_->size);
    if (rknn_mem_sync(rkModel, input_mem_, RKNN_MEMORY_SYNC_TO_DEVICE) < 0)
    {
        rknn_destroy_mem(rkModel, input_mem_);
        input_mem_ = nullptr;
        return false;
    }
    ret = rknn_set_io_mem(rkModel, input_mem_, &bound_input_attr_);
    if (ret < 0)
    {
        rknn_destroy_mem(rkModel, input_mem_);
        input_mem_ = nullptr;
        return false;
    }

    fprintf(stderr,
            "[rknn_lite] model id=%d: input DMA bound %dx%dx%d stride=%dx%d size=%u fd=%d\n",
            id, width, height, channel, input_wstride_, input_hstride_,
            input_mem_->size, input_mem_->fd);
    return true;
}

/**
 * @brief 动态切换 NPU 核心掩码
 */
bool rknn_lite::setCoreMask(rknn_core_mask mask)
{
    if (rkModel == 0) return false;
    if (mask == core_mask_) return true;  // 无变化
    int r = rknn_set_core_mask(rkModel, mask);
    if (r < 0) {
        fprintf(stderr, "[rknn_lite] setCoreMask(%d) failed ret=%d\n", mask, r);
        return false;
    }
    core_mask_ = mask;
    return true;
}

/**
 * @brief 析构函数实现
 * 
 * 释放RKNN模型资源和内存
 */
rknn_lite::~rknn_lite()
{
    if (input_mem_ && rkModel)
    {
        rknn_destroy_mem(rkModel, input_mem_);
        input_mem_ = nullptr;
    }
    if (rkModel)
    {
        ret = rknn_destroy(rkModel);
        (void)ret;
        rkModel = 0;
    }
    if (input_attrs)
    {
        delete[] input_attrs;
        input_attrs = nullptr;
    }
    if (output_attrs)
    {
        delete[] output_attrs;
        output_attrs = nullptr;
    }
    if (model_data)
    {
        free(model_data);
        model_data = nullptr;
    }
}

int rknn_lite::warmUp(std::mutex* npu_mutex)
{
    if (!isValid()) return -1;

    rknn_output* outputs = output_buffers_.prepare();
    if (!outputs) return -1;

    int warmup_ret = 0;
    {
        std::unique_lock<std::mutex> npu_lock;
        if (npu_mutex) npu_lock = std::unique_lock<std::mutex>(*npu_mutex);
        warmup_ret = rknn_run(rkModel, nullptr);
        if (warmup_ret < 0) return -1;
        warmup_ret = rknn_outputs_get(rkModel, io_num.n_output, outputs, nullptr);
        if (warmup_ret < 0) return -1;
    }

    if (!output_buffers_.validateReturned())
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: warm-up changed preallocated output contract\n",
                id);
        warmup_ret = -1;
    }

    {
        std::unique_lock<std::mutex> npu_lock;
        if (npu_mutex) npu_lock = std::unique_lock<std::mutex>(*npu_mutex);
        if (rknn_outputs_release(rkModel, io_num.n_output, outputs) < 0)
        {
            return -1;
        }
    }
    return warmup_ret;
}

/**
 * @brief 通过 DMA-BUF FD 直接进行推理（硬件直通路径）
 * @param detect_result_group 存储检测结果的结构体
 * @param src_fd 图像数据的 DMA-BUF 文件描述符
 * @param src_width 原始图像宽度
 * @param src_height 原始图像高度
 * @param src_stride 原始图像的内存对齐跨度 (Stride)
 * @return 0 表示成功，-1 表示失败
 */
int rknn_lite::prepareFromFd(int src_fd, int src_width, int src_height,
                             int src_stride, int src_height_stride,
                             size_t src_buffer_size,
                             pipeline::RgaPixelFormat src_format,
                             int rotation,
                             pipeline::RgaColorSpace color_space)
{
    prepared_input_ready_ = false;
    if (rkModel == 0 || !fd_hw_path_ready_ || !zero_copy_input_ready_ ||
        !input_mem_ || src_fd < 0 || src_width <= 0 || src_height <= 0)
    {
        return -1;
    }
    const int source_stride = src_stride > 0 ? src_stride : src_width;
    const int source_height_stride = src_height_stride > 0
        ? src_height_stride : src_height;
    if (source_stride < src_width || source_height_stride < src_height)
    {
        return -1;
    }

    if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) return -1;
    const int logical_width = rotation == 90 || rotation == 270 ? src_height : src_width;
    const int logical_height = rotation == 90 || rotation == 270 ? src_width : src_height;
    const float scale = std::min(static_cast<float>(width) / logical_width,
                                 static_cast<float>(height) / logical_height);
    int resized_w = std::min(width, std::max(2,
        static_cast<int>(std::round(logical_width * scale)) & ~1));
    int resized_h = std::min(height, std::max(2,
        static_cast<int>(std::round(logical_height * scale)) & ~1));
    if (resized_w <= 0 || resized_h <= 0) return -1;
    const int left = (width - resized_w) / 2;
    const int top = (height - resized_h) / 2;
    const bool clear_padding = !fd_padding_valid_ ||
        resized_w != fd_last_resized_w_ || resized_h != fd_last_resized_h_ ||
        left != fd_last_offset_x_ || top != fd_last_offset_y_;

    if (!rga_fd_preproc_.processFdToFdLetterbox(
            src_fd, src_width, src_height, source_stride, source_height_stride,
            src_buffer_size, src_format, input_mem_->fd, width, height,
            input_wstride_, input_hstride_, input_mem_->size,
            resized_w, resized_h, left, top, clear_padding, 114, rotation, color_space))
    {
        fd_padding_valid_ = false;
        return -1;
    }

    fd_padding_valid_ = true;
    fd_last_resized_w_ = resized_w;
    fd_last_resized_h_ = resized_h;
    fd_last_offset_x_ = left;
    fd_last_offset_y_ = top;

    prepared_scale_w_ = static_cast<float>(resized_w) / logical_width;
    prepared_scale_h_ = static_cast<float>(resized_h) / logical_height;
    prepared_pad_x_ = static_cast<float>(left);
    prepared_pad_y_ = static_cast<float>(top);
    prepared_input_ready_ = true;
    return 0;
}

int rknn_lite::inferPrepared(detect_result_group_t &detect_result_group,
                             std::mutex* npu_mutex)
{
    if (!prepared_input_ready_ || rkModel == 0 || !input_mem_) return -1;
    prepared_input_ready_ = false;
    const float scale_w = prepared_scale_w_;
    const float scale_h = prepared_scale_h_;
    const float pad_x = prepared_pad_x_;
    const float pad_y = prepared_pad_y_;

    rknn_output* outputs = output_buffers_.prepare();
    if (!outputs) return -1;

    {
        // Only RKNN runtime/NPU operations hold the global NPU lock. RGA and CPU
        // post-processing remain outside it so other model contexts can progress.
        std::unique_lock<std::mutex> npu_lock;
        if (npu_mutex) npu_lock = std::unique_lock<std::mutex>(*npu_mutex);
        ret = rknn_run(rkModel, nullptr);
        if (ret < 0) return -1;
        ret = rknn_outputs_get(rkModel, io_num.n_output, outputs, nullptr);
        if (ret < 0) return -1;
    }

    const float nms_threshold = nms_threshold_;
    const float box_conf_threshold = confidence_threshold_;
    if (!output_buffers_.validateReturned())
    {
        fprintf(stderr,
                "[rknn_lite] model id=%d: runtime changed preallocated output contract\n",
                id);
        ret = -1;
    }
    else try {
        if (io_num.n_output >= 6 && io_num.n_output % 3 == 0)
        {
            ret = post_process_yolov8(output_buffers_.pointerView(),
                output_attrs, io_num.n_output,
                height, width, box_conf_threshold, nms_threshold,
                scale_w, scale_h, pad_x, pad_y,
                &detect_result_group, class_num, postprocess_workspace_);
        }
        else ret = -1;
    } catch (const std::exception& error) {
        fprintf(stderr, "[rknn_lite] postprocess exception: %s\n", error.what());
        ret = -1;
    } catch (...) {
        fprintf(stderr, "[rknn_lite] postprocess unknown exception\n");
        ret = -1;
    }

    const int postprocess_ret = ret;
    {
        std::unique_lock<std::mutex> npu_lock;
        if (npu_mutex) npu_lock = std::unique_lock<std::mutex>(*npu_mutex);
        if (rknn_outputs_release(rkModel, io_num.n_output, outputs) < 0)
        {
            return -1;
        }
    }
    return postprocess_ret;
}
/**
 * @brief 从文件中加载数据实现
 * @param fp 文件指针
 * @param ofst 偏移量
 * @param sz 数据大小
 * @return 加载的数据
 */
static unsigned char *load_data(FILE *fp, size_t ofst, size_t sz)
{
    unsigned char *data;
    int ret;

    data = NULL;

    if (NULL == fp)
    {
        return NULL;
    }

    ret = fseek(fp, ofst, SEEK_SET);
    if (ret != 0)
    {
        printf("blob seek failure.\n");
        return NULL;
    }

    data = (unsigned char *)malloc(sz);
    if (data == NULL)
    {
        printf("buffer malloc failure.\n");
        return NULL;
    }
    ret = fread(data, 1, sz, fp);
    return data;
}

/**
 * @brief 加载模型文件实现
 * @param filename 模型文件名
 * @param model_size 模型大小
 * @return 加载的模型数据
 */
static unsigned char *load_model(const char *filename, int *model_size)
{
    FILE *fp;
    unsigned char *data;

    fp = fopen(filename, "rb");
    if (NULL == fp)
    {
        printf("Open file %s failed.\n", filename);
        return NULL;
    }

    fseek(fp, 0, SEEK_END);
    int size = ftell(fp);

    data = load_data(fp, 0, size);

    fclose(fp);

    *model_size = size;
    return data;
}

#endif
