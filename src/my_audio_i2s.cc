// I2S 直推输出（标准 Philips 格式，适用于内置 DAC 的功放 IC）。
#include "my_audio_sink.h"

#include <cstring>
#include <new>

#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char* TAG = "MyAudioI2s";

i2s_data_bit_width_t ToDataBits(uint8_t bits)
{
    switch (bits) {
        case 8:  return I2S_DATA_BIT_WIDTH_8BIT;
        case 24: return I2S_DATA_BIT_WIDTH_24BIT;
        case 32: return I2S_DATA_BIT_WIDTH_32BIT;
        case 16:
        default: return I2S_DATA_BIT_WIDTH_16BIT;
    }
}

i2s_slot_mode_t ToSlotMode(uint8_t channels)
{
    // 单声道时只发左槽；MAX98357A 的 (L+R)/2 模式也能正确出声
    return channels == 1 ? I2S_SLOT_MODE_MONO : I2S_SLOT_MODE_STEREO;
}

}  // namespace

struct I2sSink::Impl {
    I2sSinkConfig       cfg{};          // I2S 输出配置
    i2s_chan_handle_t   tx{nullptr};    // 发送句柄
    uint32_t            drain_ms{0};    // DMA 深度折算成的播放时长（排空用）
    bool                enabled{false}; // tx 已创建且通道已 enable
};

I2sSink::I2sSink(const I2sSinkConfig& cfg) : impl_(new (std::nothrow) Impl())
{
    if (impl_) impl_->cfg = cfg;
}

I2sSink::~I2sSink()
{
    Close();
    delete impl_;
    impl_ = nullptr;
}

bool I2sSink::opened() const
{
    return impl_ && impl_->tx != nullptr;
}

esp_err_t I2sSink::Open(const PcmFormat& fmt)
{
    if (!impl_) return ESP_ERR_NO_MEM;
    if (impl_->tx) Close();
    if (fmt.sample_rate == 0 || fmt.channels == 0 || fmt.channels > 2) {
        ESP_LOGE(TAG, "非法输出格式: %u Hz / %u ch",
                 static_cast<unsigned>(fmt.sample_rate), static_cast<unsigned>(fmt.channels));
        return ESP_ERR_INVALID_ARG;
    }

    i2s_chan_config_t chan_cfg = {};
    chan_cfg.id                   = impl_->cfg.port;
    chan_cfg.role                 = I2S_ROLE_MASTER;
    chan_cfg.dma_desc_num         = impl_->cfg.dma_desc_num;
    chan_cfg.dma_frame_num        = impl_->cfg.dma_frame_num;
    chan_cfg.auto_clear_after_cb  = true;   
    chan_cfg.auto_clear_before_cb = false;
    chan_cfg.allow_pd             = false;
    chan_cfg.intr_priority        = 0;

    esp_err_t err = i2s_new_channel(&chan_cfg, &impl_->tx, nullptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel 失败: 0x%X", static_cast<unsigned>(err));
        impl_->tx = nullptr;
        return err;
    }

    i2s_std_config_t std_cfg = {};
    std_cfg.clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(fmt.sample_rate);
    std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(ToDataBits(fmt.bits_per_sample),
                                                           ToSlotMode(fmt.channels));
    std_cfg.gpio_cfg.mclk = impl_->cfg.pin_mclk >= 0 ? static_cast<gpio_num_t>(impl_->cfg.pin_mclk)
                                                     : I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = static_cast<gpio_num_t>(impl_->cfg.pin_bclk);
    std_cfg.gpio_cfg.ws   = static_cast<gpio_num_t>(impl_->cfg.pin_ws);
    std_cfg.gpio_cfg.dout = static_cast<gpio_num_t>(impl_->cfg.pin_dout);
    std_cfg.gpio_cfg.din  = I2S_GPIO_UNUSED;

    err = i2s_channel_init_std_mode(impl_->tx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(impl_->tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S 初始化失败: 0x%X（检查引脚 %d/%d/%d 是否被占用）",
                 static_cast<unsigned>(err), impl_->cfg.pin_bclk, impl_->cfg.pin_ws,
                 impl_->cfg.pin_dout);
        i2s_del_channel(impl_->tx);
        impl_->tx = nullptr;
        return err;
    }

    impl_->enabled = true;
    // 排空时长 = DMA 总帧数 ÷ 采样率；
    impl_->drain_ms = impl_->cfg.dma_frame_num * impl_->cfg.dma_desc_num * 1000u / fmt.sample_rate + 1;
    ESP_LOGI(TAG, "I2S 输出 %u Hz / %u bit / %u ch（bclk=%d ws=%d dout=%d mclk=%d）",
             static_cast<unsigned>(fmt.sample_rate), static_cast<unsigned>(fmt.bits_per_sample),
             static_cast<unsigned>(fmt.channels), impl_->cfg.pin_bclk, impl_->cfg.pin_ws,
             impl_->cfg.pin_dout, impl_->cfg.pin_mclk);
    return ESP_OK;
}

esp_err_t I2sSink::Drain(uint32_t timeout_ms)
{
    // 通道没开或没使能时队列里不会有数据
    if (!impl_ || !impl_->tx || !impl_->enabled) return ESP_OK;
    if (impl_->drain_ms == 0) return ESP_OK;

    uint32_t wait_ms = impl_->drain_ms;
    if (timeout_ms && timeout_ms < wait_ms) wait_ms = timeout_ms;

    vTaskDelay(pdMS_TO_TICKS(wait_ms));
    return ESP_OK;
}

esp_err_t I2sSink::Pause()
{
    if (!impl_ || !impl_->tx || !impl_->enabled) return ESP_OK;
    // 队列里剩下的音频先放完，否则 Resume 之后这段丢失
    Drain(0);
    esp_err_t err = i2s_channel_disable(impl_->tx);
    if (err == ESP_OK) impl_->enabled = false;
    return err;
}

esp_err_t I2sSink::Resume()
{
    if (!impl_ || !impl_->tx || impl_->enabled) return ESP_OK;
    esp_err_t err = i2s_channel_enable(impl_->tx);
    if (err == ESP_OK) impl_->enabled = true;
    return err;
}

size_t I2sSink::Write(const void* data, size_t len)
{
    if (!impl_ || !impl_->tx || !impl_->enabled || !data || len == 0) return 0;

    // 写满一整块才返回：DMA 满时就等它腾位置，这个等待就是播放的节拍。
    // channel 中途被 Pause/Close（另一个线程）时会立刻返回 ESP_ERR_INVALID_STATE，
    // 不会永久卡住。
    size_t    written = 0;
    esp_err_t err = i2s_channel_write(impl_->tx, data, len, &written, portMAX_DELAY);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_write 失败: 0x%X", static_cast<unsigned>(err));
        return 0;
    }
    return written;
}

esp_err_t I2sSink::Close()
{
    if (!impl_ || !impl_->tx) return ESP_OK;

    if (impl_->enabled) i2s_channel_disable(impl_->tx);
    esp_err_t err = i2s_del_channel(impl_->tx);

    impl_->tx       = nullptr;
    impl_->enabled  = false;
    impl_->drain_ms = 0;
    return err;
}
