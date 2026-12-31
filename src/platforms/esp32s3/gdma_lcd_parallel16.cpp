/*********************************************************************************************
  ESP32-S3 LCD Peripheral Driver for General-Purpose Parallel Data Output via GDMA.

  This driver utilizes the ESP32-S3's LCD peripheral in i8080 mode for high-speed parallel 
  data output to drive HUB75 LED matrices.
  
  This implementation is designed specifically for the ESP32-S3 SoC (not S2, C3, or original ESP32).

  CREDIT & ACKNOWLEDGMENTS:
  Full credit goes to Adafruit and Phil "PaintYourDragon" Burgess for their pioneering work on 
  ESP32-S3 LCD peripheral hacking in the Adafruit Protomatter library.
  
  References:
  - Adafruit Protomatter: https://github.com/adafruit/Adafruit_Protomatter
  - Technical Insights: https://blog.adafruit.com/2022/06/21/esp32uesday-more-s3-lcd-peripheral-hacking-with-code/

  Please support Adafruit and open-source hardware development!
 ********************************************************************************************/
 
#include <sdkconfig.h>
#if defined(CONFIG_IDF_TARGET_ESP32S3)
 
#if __has_include (<hal/lcd_ll.h>)
  #pragma message "Compiling for ESP32-S3"

  #ifdef ARDUINO_ARCH_ESP32
     #include <Arduino.h>
  #endif

  #include "gdma_lcd_parallel16.hpp"
  #include "esp_attr.h"
  #include "esp_idf_version.h"

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)		
  #include "esp_private/gpio.h"
#endif  

  static const char* TAG = "Bus_Parallel16_S3";

  /**
   * @brief Accesses the hardware LCD_CAM peripheral device register structure.
   */
  lcd_cam_dev_t* getDev()
  {
    return &LCD_CAM;
  }

  void Bus_Parallel16::config(const config_t& cfg)
  {
    _cfg = cfg;
    _dev = getDev();
  }

  Bus_Parallel16::~Bus_Parallel16()
  {
    release();
    if (dma_chan) {
      gdma_disconnect(dma_chan);
      gdma_del_channel(dma_chan);
    }
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (_flip_done) vSemaphoreDelete(_flip_done);
#endif
    if (_dma_mutex) vSemaphoreDelete(_dma_mutex);
  }

  /**
   * @brief Initializes the LCD_CAM peripheral, GDMA engine, GPIO mappings, and clock routing.
   */
  bool Bus_Parallel16::init(void)
  {
    // FreeRTOS allocates these objects in internal RAM, including when DMA
    // payloads live in PSRAM. Both are retained across descriptor reallocations.
    if (!_dma_mutex) _dma_mutex = xSemaphoreCreateMutex();
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (!_flip_done) _flip_done = xSemaphoreCreateBinary();
    if (!_dma_mutex || !_flip_done) {
#else
    if (!_dma_mutex) {
#endif
      ESP_LOGE(TAG, "Failed to allocate DMA synchronization objects");
      return false;
    }

    // The LCD_CAM peripheral is disabled by default upon boot and must be explicitly enabled.
    periph_module_enable(PERIPH_LCD_CAM_MODULE);
    periph_module_reset(PERIPH_LCD_CAM_MODULE);

    // Issue a hardware reset to the LCD bus state machine
    LCD_CAM.lcd_user.lcd_reset = 1;
    esp_rom_delay_us(1000);

    // Configure the LCD peripheral source clock:
    // Select LCD module source clock: 0=Disabled, 1=XTAL_CLK, 2=PLL_D2_CLK, 3=PLL_F160M_CLK
    LCD_CAM.lcd_clock.lcd_clk_sel = 3;        // Use 160 MHz Clock Source (PLL_F160M_CLK)
    
    LCD_CAM.lcd_clock.lcd_ck_out_edge = 0;    // PCLK driven LOW during the first half cycle
    LCD_CAM.lcd_clock.lcd_ck_idle_edge = 0;   // PCLK remains LOW when idle
    
    LCD_CAM.lcd_clock.lcd_clkcnt_n = 1;       // Primary clock counter divider (must never be 0)
    LCD_CAM.lcd_clock.lcd_clk_equ_sysclk = 1; // PCLK = CLK / 1 (maintains 160 MHz base clock)

    /*
     * PSRAM Throughput Considerations:
     * When fetching DMA payloads directly from External PSRAM (SPIRAM), GDMA bandwidth 
     * is shared round-robin with CPU instruction/data caches. Slower Quad-SPI (QSPI) 
     * PSRAM requires a larger clock divisor (e.g., 8 MHz) to prevent FIFO underflows. 
     * Faster Octal-SPI (OPI) PSRAM can sustain up to ~13-16 MHz output cleanly.
     */
    bool psram_clkspeed_limit = false;
#if defined(SPIRAM_DMA_BUFFER)
    psram_clkspeed_limit = true;
#endif	 
     
    if (psram_clkspeed_limit) 
    {
        ESP_LOGI(TAG, "DMA buffer is located in PSRAM. Enforcing clock speed limits for bus stability...");   
        // Divisor 12 yields ~13.3 MHz output, balancing PSRAM bandwidth with CPU peripheral access.
        LCD_CAM.lcd_clock.lcd_clkm_div_num = 12; 
    }
    else
    {
      auto freq = (_cfg.bus_freq);
      auto _div_num = 16; // Default to 10 MHz output (160 MHz / 16)
      if (freq <= 10000000L) {      
            _div_num = 16; // 10 MHz
      } else if (freq < 20000000L) {
            _div_num = 10; // 16 MHz
      } else {
            _div_num = 7;  // ~22.8 MHz (High speed: requires short, clean signal wiring)
      }     
	  
#if defined(S3_LCD_DIV_NUM)      
      _div_num = S3_LCD_DIV_NUM; // User override via build flag
#endif      

      LCD_CAM.lcd_clock.lcd_clkm_div_num = _div_num;     
    }

    ESP_LOGI(TAG, "LCD_CAM clock divider configured to %d", (int)LCD_CAM.lcd_clock.lcd_clkm_div_num);
    ESP_LOGD(TAG, "Resulting output pixel clock frequency: %d MHz", (int)(160000000L / LCD_CAM.lcd_clock.lcd_clkm_div_num)); 

    LCD_CAM.lcd_clock.lcd_clkm_div_a = 1;     // Fractional divide denominator (0/1)
    LCD_CAM.lcd_clock.lcd_clkm_div_b = 0;     // Fractional divide numerator

    // Frame format configuration:
    // Configures the LCD peripheral for generic parallel data streaming rather than panel display output.
    LCD_CAM.lcd_ctrl.lcd_rgb_mode_en = 0;    // Enable i8080 mode (disable RGB mode)
    LCD_CAM.lcd_rgb_yuv.lcd_conv_bypass = 0; // Bypass RGB/YUV color converter
    LCD_CAM.lcd_misc.lcd_next_frame_en = 0;  // Disable auto-framing
    LCD_CAM.lcd_misc.lcd_bk_en = 1;          // Enable backlight/blanking control
    
    LCD_CAM.lcd_data_dout_mode.val = 0;      // Zero data output delay
    LCD_CAM.lcd_user.lcd_always_out_en = 1;  // Enable continuous "always out" streaming mode
    LCD_CAM.lcd_user.lcd_8bits_order = 0;    // Standard byte ordering (no swap)
    LCD_CAM.lcd_user.lcd_bit_order = 0;      // Standard bit ordering (no reverse)
    LCD_CAM.lcd_user.lcd_2byte_en = 1;       // 16-bit word mode (2 bytes per cycle)
    
    /*
     * Dummy Phase Explanation:
     * Initial dummy clock cycles are required at the start of an LCD transfer to reliably 
     * trigger GDMA output. Without dummy cycles enabled, the TX FIFO must be kept manually 
     * primed, which adds unnecessary runtime complexity.
     */
    LCD_CAM.lcd_user.lcd_dummy = 1;          // Enable dummy phase at transaction start
    LCD_CAM.lcd_user.lcd_dummy_cyclelen = 1; // Set dummy phase length to 2 clock cycles (1 + 1)
    LCD_CAM.lcd_user.lcd_cmd = 0;            // No command phase at start

    // Route parallel data signals to designated GPIO pins
    int8_t* pins = _cfg.pin_data;  

    for (int i = 0; i < 16; i++) 
    {
      if (pins[i] >= 0) { // Note: Unassigned pins set to -1 are safely ignored
        esp_rom_gpio_connect_out_signal(pins[i], LCD_DATA_OUT0_IDX + i, false, false);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)		
        gpio_func_sel((gpio_num_t)pins[i], PIN_FUNC_GPIO);
#else
        gpio_hal_iomux_func_sel(GPIO_PIN_MUX_REG[pins[i]], PIN_FUNC_GPIO);
#endif		
        gpio_set_drive_capability((gpio_num_t)pins[i], (gpio_drive_cap_t)3); // High drive strength   
      }
    }

    // Connect Write Clock (PCLK) to GPIO pin
    esp_rom_gpio_connect_out_signal(_cfg.pin_wr, LCD_PCLK_IDX, _cfg.invert_pclk, false);
	  
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)
    gpio_func_sel((gpio_num_t)_cfg.pin_wr, PIN_FUNC_GPIO);
#else	  
    gpio_hal_iomux_func_sel(GPIO_PIN_MUX_REG[_cfg.pin_wr], PIN_FUNC_GPIO);
#endif  
    gpio_set_drive_capability((gpio_num_t)_cfg.pin_wr, (gpio_drive_cap_t)3);  

    // Allocate GDMA channel and attach it to the LCD_CAM peripheral
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    // IDF6 dropped sibling_chan/direction from the alloc config and made
    // gdma_new_ahb_channel() take explicit TX/RX output handles.
    gdma_channel_alloc_config_t dma_chan_config = {};
#if defined(SPIRAM_DMA_BUFFER)
    // Keep the GDMA ISR serviceable while the flash cache is disabled.
    dma_chan_config.flags.isr_cache_safe = 1;
#endif
    esp_err_t err = gdma_new_ahb_channel(&dma_chan_config, &dma_chan, NULL);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to allocate AHB GDMA channel: %s", esp_err_to_name(err));
      return false;
    }
#elif ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)
    static gdma_channel_alloc_config_t dma_chan_config = {
      .sibling_chan = NULL,
      .direction = GDMA_CHANNEL_DIRECTION_TX,
      .flags = {
        .reserve_sibling = 0,
#if defined(SPIRAM_DMA_BUFFER)
        // Keep the GDMA ISR serviceable while the flash cache is disabled.
        .isr_cache_safe = 1
#endif
      }
    };
    esp_err_t err = gdma_new_ahb_channel(&dma_chan_config, &dma_chan);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to allocate AHB GDMA channel: %s", esp_err_to_name(err));
      return false;
    }
#else
    static gdma_channel_alloc_config_t dma_chan_config = {
      .sibling_chan = NULL,
      .direction = GDMA_CHANNEL_DIRECTION_TX,
      .flags = { .reserve_sibling = 0 }
    };
    esp_err_t err = gdma_new_channel(&dma_chan_config, &dma_chan);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to allocate GDMA channel: %s", esp_err_to_name(err));
      return false;
    }
#endif

    gdma_connect(dma_chan, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0));
    
    static gdma_strategy_config_t strategy_config = {
      .owner_check = false,
      .auto_update_desc = false,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)
      // Generate the EOF event only once the data has actually been popped from
      // the DMA FIFO, so the watchdog heartbeat reflects real output flow.
      .eof_till_data_popped = true
#endif
    };
    gdma_apply_strategy(dma_chan, &strategy_config);

#if !defined(NO_FLIP_BUFFER_WAIT) || defined(HUB75_S3_PSRAM_WATCHDOG)
    // SRAM double buffering needs EOF confirmation too (unless NO_FLIP_BUFFER_WAIT
    // is defined), and the PSRAM watchdog relies on EOF heartbeats.
    static gdma_tx_event_callbacks_t tx_cbs = {};
    tx_cbs.on_trans_eof = on_tx_eof;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0) && defined(HUB75_S3_PSRAM_WATCHDOG)
    tx_cbs.on_descr_err = on_tx_descr_err;
#endif

    esp_err_t cb_err = gdma_register_tx_event_callbacks(dma_chan, &tx_cbs, this);
    if (cb_err != ESP_OK) {
      ESP_LOGE(TAG, "Failed to register GDMA TX event callbacks: %s", esp_err_to_name(cb_err));
      gdma_disconnect(dma_chan);
      gdma_del_channel(dma_chan);
      dma_chan = nullptr;
      return false; // Never run a flip waiter or watchdog without its interrupt.
    }
#endif

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
    gdma_transfer_config_t transfer_config = {
#ifdef SPIRAM_DMA_BUFFER
      .max_data_burst_size = 64,
      .access_ext_mem = true
#else
      .max_data_burst_size = 32,
      .access_ext_mem = false
#endif
    };
    gdma_config_transfer(dma_chan, &transfer_config);
#else
    gdma_transfer_ability_t ability = {
        .sram_trans_align = 32,
        .psram_trans_align = 64,
    };
    gdma_set_transfer_ability(dma_chan, &ability);
#endif

    // Wait for any prior peripheral operation to complete
    while (LCD_CAM.lcd_user.lcd_start); 

    // Reset GDMA channel and LCD hardware state machine to ensure a clean start
    gdma_reset(dma_chan);                 
    esp_rom_delay_us(1000);
     
    LCD_CAM.lcd_user.lcd_dout        = 1; // Enable parallel data output
    LCD_CAM.lcd_user.lcd_update      = 1; // Apply updated register settings
    LCD_CAM.lcd_misc.lcd_afifo_reset = 1; // Reset LCD asynchronous TX FIFO

    return true; 
  }

  /**
   * @brief Releases allocated DMA memory descriptors and tears down peripheral bus instances.
   */
  void Bus_Parallel16::release(void)
  {
    dma_watchdog_stop();
    // Also used after init() by allocate_dma_desc_memory(): keep the channel
    // and synchronization objects, but stop hardware before freeing descriptors.
    dma_transfer_stop();
    _active_head = nullptr;

    if (_i80_bus) {
      esp_lcd_del_i80_bus(_i80_bus);
      _i80_bus = nullptr;
    }
    if (_dmadesc_a) {
      heap_caps_free(_dmadesc_a);
      _dmadesc_a = nullptr;
    }
    if (_dmadesc_b) {
      heap_caps_free(_dmadesc_b);
      _dmadesc_b = nullptr;
    }
    _dmadesc_count = 0;
    _dmadesc_a_idx = 0;
    _dmadesc_b_idx = 0;
  }

  void Bus_Parallel16::enable_double_dma_desc(void)
  {
    ESP_LOGI(TAG, "Enabled support for secondary (double buffered) DMA descriptors.");    
    _double_dma_buffer = true;
  }

  /**
   * @brief Allocates contiguous DMA descriptor arrays in DMA-capable memory.
   */
  bool Bus_Parallel16::allocate_dma_desc_memory(size_t len)
  {
    release(); // Free any existing allocations cleanly

    _dmadesc_count = len;
    ESP_LOGD(TAG, "Allocating %u descriptors (%u bytes per buffer).", 
             (unsigned int)len, (unsigned int)(sizeof(HUB75_DMA_DESCRIPTOR_T) * len));        

    _dmadesc_a = (HUB75_DMA_DESCRIPTOR_T*)heap_caps_malloc(sizeof(HUB75_DMA_DESCRIPTOR_T) * len, MALLOC_CAP_DMA);
    if (_dmadesc_a == nullptr) {
      ESP_LOGE(TAG, "ERROR: Unable to allocate memory for Primary DMA Descriptor Buffer (A).");
      return false;
    }

    if (_double_dma_buffer) {
      _dmadesc_b = (HUB75_DMA_DESCRIPTOR_T*)heap_caps_malloc(sizeof(HUB75_DMA_DESCRIPTOR_T) * len, MALLOC_CAP_DMA);
      if (_dmadesc_b == nullptr) {
        ESP_LOGE(TAG, "ERROR: Unable to allocate memory for Secondary DMA Descriptor Buffer (B). Rolling back.");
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
   * @brief Configures an individual DMA descriptor link within the chained linked-list.
   */
  void Bus_Parallel16::create_dma_desc_link(void *data, size_t size, bool dmadesc_b)
  {
    static constexpr size_t MAX_DMA_LEN = (4096 - 4); // Standard ESP32 hardware DMA chunk ceiling

    if (size > MAX_DMA_LEN) {
      size = MAX_DMA_LEN;
      ESP_LOGW(TAG, "Descriptor payload size exceeds hardware ceiling! Capped at MAX_DMA_LEN.");            
    }

    // Safety boundary check: Prevents heap corruption if descriptor generation exceeds allocation
    uint32_t current_idx = dmadesc_b ? _dmadesc_b_idx : _dmadesc_a_idx;
    if (current_idx >= _dmadesc_count) {
      ESP_LOGE(TAG, "Attempted to populate descriptor %u beyond allocated length %u (Buffer %c)",
               current_idx, _dmadesc_count, dmadesc_b ? 'B' : 'A');
      return;
    }

    HUB75_DMA_DESCRIPTOR_T* target_array = dmadesc_b ? _dmadesc_b : _dmadesc_a;
    HUB75_DMA_DESCRIPTOR_T* desc = &target_array[current_idx];
    bool is_last = (current_idx == (_dmadesc_count - 1));

    desc->dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
    desc->dw0.suc_eof = is_last ? 1 : 0;
    desc->dw0.size = size;
    desc->dw0.length = size;
    desc->buffer = data;

    // Link next descriptor pointer in chain, or wrap back to head [0] if at EOF
    if (is_last) {
      desc->next = (dma_descriptor_t*)&target_array[0]; 
      ESP_LOGV(TAG, "Final descriptor in Buffer %c created; linking back to head [0].", dmadesc_b ? 'B' : 'A');
    } else {
      desc->next = (dma_descriptor_t*)&target_array[current_idx + 1]; 
    }

    if (dmadesc_b) {
      _dmadesc_b_idx++;
    } else {
      _dmadesc_a_idx++;
    }
  }

  /**
   * @brief Begins hardware GDMA transmission to the LCD peripheral.
   */
  void Bus_Parallel16::dma_transfer_start()
  {
    if (!dma_chan || !_dmadesc_a) return;
    xSemaphoreTake(_dma_mutex, portMAX_DELAY);
    portENTER_CRITICAL(&_state_lock);
    if (_running) {
      portEXIT_CRITICAL(&_state_lock);
      xSemaphoreGive(_dma_mutex);
      return;
    }
    if (_active_head == nullptr) {
      _active_head = &_dmadesc_a[0]; // Default to the primary buffer
    }
#if defined(HUB75_S3_PSRAM_WATCHDOG)
    _eof_count   = 0;
    _dma_fault   = false;
#endif
    _running     = true;
    portEXIT_CRITICAL(&_state_lock);

    // Only PSRAM-backed DMA payloads are susceptible to bandwidth starvation.
    dma_watchdog_start();

    ESP_ERROR_CHECK(gdma_start(dma_chan, (intptr_t)_active_head));
    esp_rom_delay_us(100);                          // Allow pipeline to settle before triggering transmission
    LCD_CAM.lcd_user.lcd_start = 1;                 // Trigger LCD peripheral data transmission
    xSemaphoreGive(_dma_mutex);
  }

  /**
   * @brief Halts hardware GDMA transmission and resets peripheral flags.
   */
  void Bus_Parallel16::dma_transfer_stop()
  {
    if (!_dma_mutex) return;
    xSemaphoreTake(_dma_mutex, portMAX_DELAY);

    if (dma_chan) {
      LCD_CAM.lcd_user.lcd_reset = 1;
      LCD_CAM.lcd_user.lcd_update = 1;
      ESP_ERROR_CHECK(gdma_stop(dma_chan));
      ESP_ERROR_CHECK(gdma_reset(dma_chan));
    }
    // Only a completed hardware stop may substitute for target-chain EOF.
    // Restart, if requested later, uses _active_head (the requested buffer).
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
  * @brief Selects the repeating DMA linked-list loop for the requested framebuffer.
   */
  void Bus_Parallel16::set_dma_output_buffer(int back_buffer_id)
  {
    if (!_double_dma_buffer || !_dmadesc_a || !_dmadesc_b || !_dmadesc_count) return;
    xSemaphoreTake(_dma_mutex, portMAX_DELAY);
    auto *target = back_buffer_id ? _dmadesc_b : _dmadesc_a;
    auto *previous = back_buffer_id ? _dmadesc_a : _dmadesc_b;
    auto *target_tail = &target[_dmadesc_count - 1];

#if !defined(NO_FLIP_BUFFER_WAIT)
    // Single drawing/flip producer, including at the MatrixPanel layer. Drain
    // a prior stop/EOF token before arming this request, never after publication.
    while (xSemaphoreTake(_flip_done, 0) == pdTRUE) {}
#endif
    portENTER_CRITICAL(&_state_lock);
#if !defined(NO_FLIP_BUFFER_WAIT)
    configASSERT(_pending_tail == nullptr);
    const bool wait = _running && _active_head != target;
#endif
    _active_head = target; // Recovery must restart at the requested chain.
    // Descriptors are uncached internal DMA RAM. Restore the target self-loop
    // BEFORE publishing the old chain's cross-link, with hardware write barriers.
    __atomic_store_n(&target_tail->next, target, __ATOMIC_RELEASE);
    __atomic_store_n(&previous[_dmadesc_count - 1].next, target, __ATOMIC_RELEASE);
    __sync_synchronize();
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (wait) _pending_tail = target_tail;
#endif
    portEXIT_CRITICAL(&_state_lock);
    xSemaphoreGive(_dma_mutex);

#if !defined(NO_FLIP_BUFFER_WAIT)
    if (wait) {
      // Not the first arbitrary EOF: an old-chain EOF can be late, or its next
      // link may have been prefetched. Only EOF at the TARGET tail proves that
      // GDMA traversed the new self-loop and no longer reads the old framebuffer.
      // No unsafe timeout: stop or PSRAM recovery can unblock a stalled flip.
      while (xSemaphoreTake(_flip_done, portMAX_DELAY) != pdTRUE) {}
    }
#endif
  }

#if !defined(NO_FLIP_BUFFER_WAIT) || defined(HUB75_S3_PSRAM_WATCHDOG)
  /**
   * @brief GDMA TX EOF ISR callback. Acts as a per-frame heartbeat and flip completion signal.
   *
   * The return value requests a task yield; it does NOT stop the DMA channel.
   */
  bool IRAM_ATTR Bus_Parallel16::on_tx_eof(gdma_channel_handle_t, gdma_event_data_t *evt, void *user)
  {
    auto *self = static_cast<Bus_Parallel16 *>(user);
    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_ISR(&self->_state_lock);
#if defined(HUB75_S3_PSRAM_WATCHDOG)
    self->_eof_count++;
#endif
#if !defined(NO_FLIP_BUFFER_WAIT)
    if (self->_pending_tail && evt->tx_eof_desc_addr == (intptr_t)self->_pending_tail) {
      self->_pending_tail = nullptr;
      xSemaphoreGiveFromISR(self->_flip_done, &woken);
    }
#else
    (void)evt;
#endif
    portEXIT_CRITICAL_ISR(&self->_state_lock);
    return woken == pdTRUE;
  }
#endif

#if defined(HUB75_S3_PSRAM_WATCHDOG)
  /**
   * @brief GDMA TX descriptor-error ISR callback.
   *
   * The watchdog task performs stop/reset/restart; returning false only means
   * this callback did not wake a higher priority task.
   */
  bool IRAM_ATTR Bus_Parallel16::on_tx_descr_err(gdma_channel_handle_t, gdma_event_data_t *, void *user)
  {
    auto *self = static_cast<Bus_Parallel16 *>(user);
    portENTER_CRITICAL_ISR(&self->_state_lock);
    self->_dma_fault = true;
    portEXIT_CRITICAL_ISR(&self->_state_lock);
    return false;
  }

  /**
   * @brief Restarts the GDMA/LCD_CAM pipeline after a detected stall.
   *
   * Must be called from task context (not from the GDMA ISR) so that the
   * settle delay and logging are safe.
   */
  void Bus_Parallel16::dma_recover()
  {
    if (!_dma_mutex) return;
    xSemaphoreTake(_dma_mutex, portMAX_DELAY);
    // _running writes also hold this mutex; stop cannot race the restart.
    if (!_running) {
      xSemaphoreGive(_dma_mutex);
      return;
    }

    portENTER_CRITICAL(&_state_lock);
    const uint32_t eof_count = _eof_count;
    const bool dma_fault = _dma_fault;
    portEXIT_CRITICAL(&_state_lock);
    ESP_LOGW(TAG, "GDMA stall/fault detected (eof=%u, fault=%d) - restarting transfer",
             (unsigned int)eof_count, (int)dma_fault);

    // Quiesce the DMA engine and reset its FSM/FIFO pointers.
    ESP_ERROR_CHECK(gdma_stop(dma_chan));
    ESP_ERROR_CHECK(gdma_reset(dma_chan));

    // Reset the LCD_CAM state machine and its asynchronous TX FIFO. Restarting
    // GDMA alone will not recover a stalled LCD_CAM state machine.
    LCD_CAM.lcd_user.lcd_reset = 1;
    LCD_CAM.lcd_user.lcd_update = 1;
    LCD_CAM.lcd_misc.lcd_afifo_reset = 1;

    if (_active_head == nullptr) {
      _active_head = &_dmadesc_a[0];
    }

    portENTER_CRITICAL(&_state_lock);
    _dma_fault = false;
    _eof_count = 0;
    // Do not acknowledge a flip just because recovery reset the engine. Keep
    // its target armed until a real target EOF (or an explicit stop).
    portEXIT_CRITICAL(&_state_lock);

    ESP_ERROR_CHECK(gdma_start(dma_chan, (intptr_t)_active_head));
    esp_rom_delay_us(100);
    LCD_CAM.lcd_user.lcd_start = 1;
    xSemaphoreGive(_dma_mutex);
  }

  /**
   * @brief Watchdog task: detects a stalled EOF heartbeat and recovers.
   */
  void Bus_Parallel16::dma_watchdog_task(void *arg)
  {
    auto *self = static_cast<Bus_Parallel16 *>(arg);
    uint32_t last_eof   = 0;
    uint32_t stalled_ms = 0;

    for (;;) {
      vTaskDelay(pdMS_TO_TICKS(20));

      portENTER_CRITICAL(&self->_state_lock);
      const bool running = self->_running;
      const bool fault = self->_dma_fault;
      const uint32_t now = self->_eof_count;
      portEXIT_CRITICAL(&self->_state_lock);

      if (!running) {
        last_eof   = now;
        stalled_ms = 0;
        continue;
      }

      if (fault) {
        self->dma_recover();
        last_eof   = 0;
        stalled_ms = 0;
        continue;
      }

      if (now == last_eof) {
        stalled_ms += 20;
        if (stalled_ms >= 160) { // Tolerate large low-FPS PSRAM chains without false restarts
          self->dma_recover();
          last_eof   = 0;
          stalled_ms = 0;
          continue;
        }
      } else {
        stalled_ms = 0;
      }
      last_eof = now;
    }
  }

  /**
   * @brief Starts the PSRAM starvation watchdog task (idempotent).
   */
  void Bus_Parallel16::dma_watchdog_start()
  {
    if (_watchdog_task) {
      return;
    }

    BaseType_t res = xTaskCreatePinnedToCore(dma_watchdog_task, "hub75_dma_wd",
                                             3072, this, 2, &_watchdog_task, 0);
    if (res != pdPASS) {
      ESP_LOGE(TAG, "Failed to create GDMA watchdog task");
      _watchdog_task = nullptr;
    }
  }

  /**
   * @brief Stops the PSRAM starvation watchdog task.
   */
  void Bus_Parallel16::dma_watchdog_stop()
  {
    if (_watchdog_task) {
      // Never delete the watchdog while it owns the hardware mutex: that would
      // strand stop/release forever. Destruction itself is exclusively owned.
      xSemaphoreTake(_dma_mutex, portMAX_DELAY);
      vTaskDelete(_watchdog_task);
      _watchdog_task = nullptr;
      xSemaphoreGive(_dma_mutex);
    }
  }
#endif // HUB75_S3_PSRAM_WATCHDOG

#endif
#endif
