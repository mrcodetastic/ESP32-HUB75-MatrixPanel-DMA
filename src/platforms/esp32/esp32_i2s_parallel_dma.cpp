/*----------------------------------------------------------------------------/
  Parallel I2S DMA Bus Driver for ESP32 and ESP32-S2 SoCs.

  Based on LovyanGFX parallel I2S engine and Sprite_TM's original parallel 
  I2S hack, heavily modified for HUB75 LED matrix driving by mrcodetastic.

  Refactor Improvements:
  - Preserved original peripheral register documentation and timing notes.
  - Standardized dual-buffer safety bounds checking to prevent heap corruption.
  - Polished code formatting and inline explanation blocks for hardware registers.
/----------------------------------------------------------------------------*/
#include <sdkconfig.h>
#if defined (CONFIG_IDF_TARGET_ESP32) || defined (CONFIG_IDF_TARGET_ESP32S2)

#include "esp32_i2s_parallel_dma.hpp"

#if defined (CONFIG_IDF_TARGET_ESP32S2)
  #pragma message "Compiling for ESP32-S2"
#else
  #pragma message "Compiling for original ESP32 (released 2016)"  
#endif

#include <driver/gpio.h>
#include <esp_err.h>
#include <esp_log.h>
#if __has_include(<esp_private/periph_ctrl.h>)
#include <esp_private/periph_ctrl.h>
#else
#include <driver/periph_ctrl.h>
#endif
#include <esp_rom_gpio.h>
#include <soc/dport_reg.h>
#include <soc/gpio_sig_map.h>
#include <soc/rtc.h>
#include <inttypes.h>
#if defined (CONFIG_IDF_TARGET_ESP32S2)
#include <soc/system_reg.h>  // DPORT_PERIP_*_REG / DPORT_I2S0_* for the ESP32-S2 path
#endif

#if defined (ARDUINO_ARCH_ESP32)
#include <Arduino.h>
#endif

static const char* TAG = "Bus_Parallel16_I2S";

/**
 * @brief Retrieves the target I2S hardware peripheral device structure pointer.
 */
i2s_dev_t* getDev()
{
  #if defined (CONFIG_IDF_TARGET_ESP32S2)
    return &I2S0;
  #else
    return (ESP32_I2S_DEVICE == 0) ? &I2S0 : &I2S1;
  #endif
}

/**
 * @brief Configures output direction and drive strength for designated GPIO pins.
 */
void _gpio_pin_init(int pin)
{
    if (pin >= 0) {
      esp_rom_gpio_pad_select_gpio(pin);
      gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
      gpio_set_drive_capability((gpio_num_t)pin, (gpio_drive_cap_t)3); // Max drive strength     
    }
}

/**
 * @brief 20 MHz, 10 MHz, or 8 MHz output
 */
static unsigned int i2s_clkm_div_num_for_freq(unsigned int freq)
{
    if (freq <= 8000000)  return 5;
    if (freq <= 10000000) return 4;
    return 2;
}

/**
 * @brief Computes required memory word alignment width based on parallel bus bit width.
 */
inline int i2s_parallel_get_memory_width(int port, int width) {
  switch(width) {
    case 8:
    #if !defined (CONFIG_IDF_TARGET_ESP32S2)   
      // Only I2S1 on legacy ESP32 supports single-byte (8-bit) parallel memory packing
      if (port == 1) return 1;
      else return 2;
    #else 
      return 1;
    #endif

    case 16:
      return 2;
    case 24:
      return 4;
    default:
      return -ESP_ERR_INVALID_ARG;
  }
}

void Bus_Parallel16::config(const config_t& cfg)
{
    ESP_LOGI(TAG, "Performing configuration for ESP32 / ESP32-S2 parallel bus");
    _cfg = cfg;
    _dev = getDev();
}

Bus_Parallel16::~Bus_Parallel16()
{
    release();
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (_intr_handle) {
      esp_intr_free(_intr_handle);
      _intr_handle = nullptr;
    }
    if (_flip_done) {
      vSemaphoreDelete(_flip_done);
      _flip_done = nullptr;
    }
#endif
    if (_dma_mutex) {
      vSemaphoreDelete(_dma_mutex);
      _dma_mutex = nullptr;
    }
}

/**
 * @brief Initializes the I2S peripheral parallel LCD mode, clock prescalers, and DMA engine.
 */
bool Bus_Parallel16::init(void) 
{
    ESP_LOGI(TAG, "Performing DMA bus init() for ESP32 / ESP32-S2");

    if (_cfg.parallel_width != 16) {
      ESP_LOGE(TAG, "Error: Parallel bus width must be configured to 16 bits!");
      return false;
    }   

    if (!_dma_mutex) _dma_mutex = xSemaphoreCreateMutex();
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (!_flip_done) _flip_done = xSemaphoreCreateBinary();
    if (!_dma_mutex || !_flip_done) {
#else
    if (!_dma_mutex) {
#endif
      ESP_LOGE(TAG, "Failed to allocate I2S DMA synchronization objects");
      return false;
    }

    auto dev = _dev;
    volatile int iomux_signal_base;
    volatile int iomux_clock;

    // Peripheral module reset & enable
    if (ESP32_I2S_DEVICE == I2S_NUM_0) {
#if defined (CONFIG_IDF_TARGET_ESP32S2)
        // IDF6's ESP32-S2 periph_defs.h only exposes shared_periph_module_t
        // (TIMG/UHCI/SPI/RNG/WIFI/...) and no longer has PERIPH_I2S0_MODULE,
        // so gate I2S0's clock/reset directly via the DPORT/system registers.
        DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN0_REG, DPORT_I2S0_RST);
        DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN0_REG, DPORT_I2S0_RST);
        DPORT_SET_PERI_REG_MASK(DPORT_PERIP_CLK_EN_REG, DPORT_I2S0_CLK_EN);
#else
        periph_module_reset(PERIPH_I2S0_MODULE);
        periph_module_enable(PERIPH_I2S0_MODULE);
#endif

        iomux_clock = I2S0O_WS_OUT_IDX;

        switch(_cfg.parallel_width) {
          case 8:
          case 16:
            iomux_signal_base = I2S0O_DATA_OUT8_IDX;
            break;
          case 24:
            iomux_signal_base = I2S0O_DATA_OUT0_IDX;
            break;
          default:
            return false;
        }
    } 
    #if !defined (CONFIG_IDF_TARGET_ESP32S2)  
    else {
        // IDF6 dropped PERIPH_I2S1_MODULE from periph_defs.h (classic ESP32 keeps
        // only PERIPH_I2S0_MODULE), so drive I2S1's clock/reset via the DPORT
        // registers directly. These are also what the old periph_module_*() I2S1
        // helpers touched on IDF5, so this works across IDF5/IDF6.
        DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_I2S1_RST);
        DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG, DPORT_I2S1_RST);
        DPORT_SET_PERI_REG_MASK(DPORT_PERIP_CLK_EN_REG, DPORT_I2S1_CLK_EN);
        iomux_clock = I2S1O_WS_OUT_IDX;

        switch(_cfg.parallel_width) {
          case 16:
            iomux_signal_base = I2S1O_DATA_OUT8_IDX;
            break;
          case 8:
          case 24:
            iomux_signal_base = I2S1O_DATA_OUT0_IDX;
            break;
          default:
            return false;
        }
    }
    #endif 

    int bus_width = _cfg.parallel_width;

    // GPIO pin setup
    _gpio_pin_init(_cfg.pin_rd); 
    _gpio_pin_init(_cfg.pin_wr); // Write clock pin
    _gpio_pin_init(_cfg.pin_rs); 

    int8_t* pins = _cfg.pin_data;  
    for (int i = 0; i < bus_width; i++) {
        _gpio_pin_init(pins[i]);
    }

    // Connect clock signal to write clock pin via GPIO matrix
    esp_rom_gpio_connect_out_signal(_cfg.pin_wr, iomux_clock, _cfg.invert_pclk, 0); 
  
    for (size_t i = 0; i < bus_width; i++) {
      if (pins[i] >= 0) {
        esp_rom_gpio_connect_out_signal(pins[i], iomux_signal_base + i, false, false);
      }
    }

    // Clock divider configuration
    unsigned int freq = _cfg.bus_freq;    
    dev->sample_rate_conf.val = 0;
    dev->sample_rate_conf.rx_bits_mod = bus_width;
    dev->sample_rate_conf.tx_bits_mod = bus_width;

#if defined (CONFIG_IDF_TARGET_ESP32S2) 
    /*
     * ESP32-S2 TRM Reference (Page 675):
     * In I2S LCD parallel mode accessing external RAM via EDMA, clock frequencies 
     * should remain <= 12.5 MHz for 9-16 bit parallel outputs to prevent DMA underflows.
     */
    dev->clkm_conf.clk_sel = 2;         // 160 MHz Source (PLL_160M_CLK)
    dev->clkm_conf.clkm_div_a = 1;      // Denominator
    dev->clkm_conf.clkm_div_b = 0;      // Numerator

    unsigned int _div_num = i2s_clkm_div_num_for_freq(freq);
    dev->clkm_conf.clkm_div_num = _div_num;	 
    dev->clkm_conf.clk_en = 1;

    // TRM Note: I2S_TX_BCK_DIV_NUM must never be configured as 1 on ESP32-S2.
    dev->sample_rate_conf.rx_bck_div_num = 2;
    dev->sample_rate_conf.tx_bck_div_num = 2;   
#else  
    /*
     * Legacy ESP32 Clock Configuration:
     * In LCD master transmit mode, the WS clock frequency is half of f-bck.
     */
    dev->sample_rate_conf.tx_bck_div_num = 2; // Mandatory div 2 per ESP32 manual   
    dev->sample_rate_conf.rx_bck_div_num = 2;

    dev->clkm_conf.clka_en    = 0;            // Use 80 MHz system clock (PLL_D2_CLK)
    dev->clkm_conf.clkm_div_a = 1;      
    dev->clkm_conf.clkm_div_b = 0;      

    unsigned int _div_num = i2s_clkm_div_num_for_freq(freq);
    ESP_LOGD(TAG, "I2S pll_d2_clock clkm_div_num set to: %" PRIu32, (uint32_t)_div_num);    		
    dev->clkm_conf.clkm_div_num = _div_num;  
#endif

    // I2S Configuration 2 Register Setup
    dev->conf2.val = 0;
    dev->conf2.lcd_en = 1;          // Enable LCD mode
    dev->conf2.lcd_tx_wrx2_en = 0; 
    dev->conf2.lcd_tx_sdx2_en = 0;    

    dev->conf.val = 0;   
    
#if defined (CONFIG_IDF_TARGET_ESP32S2)  
    dev->conf.tx_dma_equal = 1;     // S2 specific: Ensure equal length DMA buffers
    dev->conf.pre_req_en = 1;       // S2 specific: Enable I2S data pre-request
#endif

    // Setup DMA FIFO registers
    dev->fifo_conf.val = 0;  
    dev->fifo_conf.rx_data_num = 32; 
    dev->fifo_conf.tx_data_num = 32;  
    dev->fifo_conf.dscr_en     = 1;  // Enable descriptors for DMA transfers

#if !defined (CONFIG_IDF_TARGET_ESP32S2)  
    if (_cfg.parallel_width == 8) {
      dev->conf2.lcd_tx_wrx2_en = 1;  // Duplicate single byte output on half-clocks
    }

    if (_cfg.parallel_width == 24) {
      dev->fifo_conf.tx_fifo_mod = 3; // 32-bit linear loading
    } else {
      dev->fifo_conf.tx_fifo_mod = 1; // 16-bit single channel mode
    }
  
    dev->fifo_conf.rx_fifo_mod_force_en = 1;
    dev->fifo_conf.tx_fifo_mod_force_en = 1;
    
    dev->conf_chan.val = 0;
    dev->conf_chan.tx_chan_mod = 1;
    dev->conf_chan.rx_chan_mod = 1;
#endif  

    // Reset FIFO buffers
    dev->conf.rx_fifo_reset = 1;
#if defined (CONFIG_IDF_TARGET_ESP32S2)
    while(dev->conf.rx_fifo_reset_st); 
#endif

    dev->conf.rx_fifo_reset = 0;
    dev->conf.tx_fifo_reset = 1;

#if defined (CONFIG_IDF_TARGET_ESP32S2)
    while(dev->conf.tx_fifo_reset_st); 
#endif
    dev->conf.tx_fifo_reset = 0;

    // Reset DMA peripheral
    dev->lc_conf.in_rst = 1;
    dev->lc_conf.in_rst = 0;
    dev->lc_conf.out_rst = 1;
    dev->lc_conf.out_rst = 0;
    
    dev->lc_conf.ahbm_rst = 1;
    dev->lc_conf.ahbm_rst = 0;

    dev->in_link.val = 0;
    dev->out_link.val = 0;    

    // Reset device state machine
    dev->conf.rx_reset = 1;
    dev->conf.tx_reset = 1;
    dev->conf.rx_reset = 0;
    dev->conf.tx_reset = 0;  

    dev->conf1.val = 0;
    dev->conf1.tx_stop_en = 0; 
    dev->timing.val = 0;

    // Mask and clear all I2S interrupts; out_eof is armed on demand during double-buffer flips
    dev->int_ena.val = 0;
    dev->int_clr.val = ~0U;

#if !defined(NO_FLIP_BUFFER_WAIT)
    if (!_intr_handle) {
#if defined (CONFIG_IDF_TARGET_ESP32S2)
      const int intr_src = ETS_I2S0_INTR_SOURCE;
#else
      const int intr_src = (ESP32_I2S_DEVICE == I2S_NUM_0) ? ETS_I2S0_INTR_SOURCE : ETS_I2S1_INTR_SOURCE;
#endif
      esp_err_t err = esp_intr_alloc(intr_src, ESP_INTR_FLAG_IRAM, on_i2s_eof_isr, this, &_intr_handle);
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register I2S EOF ISR: %s", esp_err_to_name(err));
        return false;
      }
    }
#endif

    return true;
}

/**
 * @brief Frees allocated descriptor arrays in DMA memory while keeping channel/sync handles.
 */
void Bus_Parallel16::release(void)
{
    dma_transfer_stop();
    _active_head = nullptr;

    if (_dmadesc_a) {
      heap_caps_free(_dmadesc_a);
      _dmadesc_a = nullptr;
    }
    if (_dmadesc_b) {
      heap_caps_free(_dmadesc_b);
      _dmadesc_b = nullptr;
    }
    _dmadesc_count = 0;
    _dmadesc_last = 0;
    _dmadesc_a_idx = 0;
    _dmadesc_b_idx = 0;
}

void Bus_Parallel16::enable_double_dma_desc(void)
{
    _double_dma_buffer = true;
}

/**
 * @brief Allocates linked-list descriptor memory from DMA-capable RAM caps.
 */
bool Bus_Parallel16::allocate_dma_desc_memory(size_t len)
{
    release(); 
    
    _dmadesc_count = len; 
    _dmadesc_last  = len - 1; 

    ESP_LOGI(TAG, "Allocating memory for %" PRIu32 " DMA descriptors.", (uint32_t)len);    

    _dmadesc_a = (HUB75_DMA_DESCRIPTOR_T*)heap_caps_malloc(sizeof(HUB75_DMA_DESCRIPTOR_T) * len, MALLOC_CAP_DMA);
    if (_dmadesc_a == nullptr) {
      ESP_LOGE(TAG, "ERROR: Unable to allocate Primary DMA Descriptor Buffer (A).");
      return false;
    }

    if (_double_dma_buffer) {
      _dmadesc_b = (HUB75_DMA_DESCRIPTOR_T*)heap_caps_malloc(sizeof(HUB75_DMA_DESCRIPTOR_T) * len, MALLOC_CAP_DMA);
      if (_dmadesc_b == nullptr) {
        ESP_LOGE(TAG, "ERROR: Unable to allocate Secondary DMA Descriptor Buffer (B). Rolling back.");
        heap_caps_free(_dmadesc_a);
        _dmadesc_a = nullptr;
        _double_dma_buffer = false;
        return false;
      }
    }
    
    _dmadesc_a_idx = 0;
    _dmadesc_b_idx = 0;

    return true;
}

/**
 * @brief Configures a single hardware DMA linked-list descriptor link.
 */
void Bus_Parallel16::create_dma_desc_link(void *data, size_t size, bool dmadesc_b)
{
    static constexpr size_t MAX_DMA_LEN = (4096 - 4);

    if (size > MAX_DMA_LEN) {
      size = MAX_DMA_LEN;
      ESP_LOGW(TAG, "DMA descriptor payload size capped at MAX_DMA_LEN!");            
    }

    // Bounds safety guard: Prevents buffer overflow if descriptor allocation count is exceeded
    uint32_t current_idx = dmadesc_b ? _dmadesc_b_idx : _dmadesc_a_idx;
    if (current_idx >= _dmadesc_count) {
      ESP_LOGE(TAG, "Attempted to populate descriptor %" PRIu32 " beyond allocated length %" PRIu32 " (Buffer %c)",
               current_idx, (uint32_t)_dmadesc_count, dmadesc_b ? 'B' : 'A');
      return;
    }

    HUB75_DMA_DESCRIPTOR_T* target_array = dmadesc_b ? _dmadesc_b : _dmadesc_a;
    volatile lldesc_t* dmadesc = &target_array[current_idx];
    bool is_last = (current_idx == _dmadesc_last);

    // If at EOF, link next pointer back to head [0] of the buffer
    volatile lldesc_t* next = is_last ? target_array : &target_array[current_idx + 1];

    if (is_last) {
      ESP_LOGW(TAG, "Final DMA descriptor [%" PRIu32 "] populated; linking back to head [0].", current_idx);             
    } 

    dmadesc->size     = size;
    dmadesc->length   = size;
    dmadesc->buf      = (uint8_t*)data; 
    dmadesc->eof      = is_last ? 1 : 0;         
    dmadesc->sosf     = 0;         
    dmadesc->owner    = 1;         
    dmadesc->qe.stqe_next = (lldesc_t*)next;         
    dmadesc->offset   = 0;       

    if (dmadesc_b) {
      _dmadesc_b_idx++; 
    } else {
      _dmadesc_a_idx++; 
    }
}

/**
 * @brief Starts parallel I2S DMA transfers.
 */
void Bus_Parallel16::dma_transfer_start()
{
    if (!_dev || !_dmadesc_a || !_dma_mutex) return;
    xSemaphoreTake(_dma_mutex, portMAX_DELAY);
    portENTER_CRITICAL(&_state_lock);
    if (_running) {
      portEXIT_CRITICAL(&_state_lock);
      xSemaphoreGive(_dma_mutex);
      return;
    }
    if (_active_head == nullptr) {
      _active_head = &_dmadesc_a[0];
    }
    _running = true;
    portEXIT_CRITICAL(&_state_lock);

    auto dev = _dev;
    // Preserve I2S_OUT_EOF_MODE (bit 8) so EOF fires after the FIFO pops the payload
    dev->lc_conf.val = I2S_OUT_DATA_BURST_EN | I2S_OUTDSCR_BURST_EN | I2S_OUT_EOF_MODE;
    dev->out_link.addr = (uint32_t)_active_head;
    dev->out_link.stop  = 0; 
    dev->out_link.start = 1;
    dev->conf.tx_start  = 1;
    xSemaphoreGive(_dma_mutex);
}

/**
 * @brief Stops parallel I2S DMA transfers.
 */
void Bus_Parallel16::dma_transfer_stop()
{
    if (!_dma_mutex) return;
    xSemaphoreTake(_dma_mutex, portMAX_DELAY);
    if (_dev) {
      _dev->out_link.stop = 1;
      _dev->out_link.start = 0;
      _dev->conf.tx_start = 0;
      _dev->int_ena.out_eof = 0;
      _dev->int_clr.out_eof = 1;
    }
    portENTER_CRITICAL(&_state_lock);
    _running = false;
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (_pending_tail) {
      _pending_tail = nullptr;
      xSemaphoreGive(_flip_done);
    }
#endif
    portEXIT_CRITICAL(&_state_lock);
    xSemaphoreGive(_dma_mutex);
}

/**
 * @brief Selects the circular DMA chain for the requested output buffer.
 *        Unless NO_FLIP_BUFFER_WAIT is defined, blocks until the hardware
 *        finishes a full sweep of the target chain (matching ESP32-S3).
 */
void Bus_Parallel16::set_dma_output_buffer(int buffer_id)
{
    if (!_double_dma_buffer || !_dmadesc_a || !_dmadesc_b || !_dmadesc_count || !_dma_mutex) return;

    xSemaphoreTake(_dma_mutex, portMAX_DELAY);
    auto *target   = (buffer_id == 1) ? _dmadesc_b : _dmadesc_a;
    auto *previous = (buffer_id == 1) ? _dmadesc_a : _dmadesc_b;
    auto *target_tail = &target[_dmadesc_last];

#if !defined(NO_FLIP_BUFFER_WAIT)
    while (xSemaphoreTake(_flip_done, 0) == pdTRUE) {}
#endif

    portENTER_CRITICAL(&_state_lock);
#if !defined(NO_FLIP_BUFFER_WAIT)
    const bool wait = _running && _active_head != target;
#endif
    _active_head = target;

    // Restore target self-loop before linking the old chain's tail across to target
    __atomic_store_n(&target_tail->qe.stqe_next, target, __ATOMIC_RELEASE);
    __atomic_store_n(&previous[_dmadesc_last].qe.stqe_next, target, __ATOMIC_RELEASE);
    __sync_synchronize();

#if !defined(NO_FLIP_BUFFER_WAIT)
    if (wait) {
      _pending_tail = target_tail;
      _dev->int_clr.out_eof = 1;
      _dev->int_ena.out_eof = 1;
    }
#endif
    portEXIT_CRITICAL(&_state_lock);
    xSemaphoreGive(_dma_mutex);

#if !defined(NO_FLIP_BUFFER_WAIT)
    if (wait) {
      while (xSemaphoreTake(_flip_done, portMAX_DELAY) != pdTRUE) {}
    }
#endif
}

#if !defined(NO_FLIP_BUFFER_WAIT)
void IRAM_ATTR Bus_Parallel16::on_i2s_eof_isr(void* arg)
{
    auto *self = static_cast<Bus_Parallel16*>(arg);
    volatile i2s_dev_t *dev = self->_dev;
    if (!dev || !dev->int_st.out_eof) return;

    const uint32_t eof_addr = dev->out_eof_des_addr;
    dev->int_clr.out_eof = 1;

    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_ISR(&self->_state_lock);
    if (self->_pending_tail && eof_addr == reinterpret_cast<uint32_t>(self->_pending_tail)) {
      self->_pending_tail = nullptr;
      dev->int_ena.out_eof = 0;
      xSemaphoreGiveFromISR(self->_flip_done, &woken);
    }
    portEXIT_CRITICAL_ISR(&self->_state_lock);

    if (woken == pdTRUE) {
      portYIELD_FROM_ISR();
    }
}
#endif

#endif
