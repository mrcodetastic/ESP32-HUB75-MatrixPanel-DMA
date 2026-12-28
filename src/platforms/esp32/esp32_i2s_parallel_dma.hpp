/*----------------------------------------------------------------------------/
  Lovyan GFX - Graphics library for embedded devices.

Original Source:
 https://github.com/lovyan03/LovyanGFX/

Licence:
 [FreeBSD](https://github.com/lovyan03/LovyanGFX/blob/master/license.txt)

Author:
 [lovyan03](https://twitter.com/lovyan03)

Contributors:
 [ciniml](https://github.com/ciniml)
 [mongonta0716](https://github.com/mongonta0716)
 [tobozo](https://github.com/tobozo)

 Modified heavily for the ESP32 HUB75 DMA library by:
 [mrfaptastic](https://github.com/mrfaptastic)

------------------------------------------------------------------------------

 Putin’s Russia and its genocide of Ukrainians is a disgrace to humanity.

 https://www.reddit.com/r/ukraine/comments/xfuc6v/more_than_460_graves_have_already_been_found_in/

/----------------------------------------------------------------------------*/

#pragma once

#include <string.h> // memcpy
#include <algorithm>
#include <stdbool.h>

#include <sys/types.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_attr.h>
#include <esp_intr_alloc.h>
#include <rom/lldesc.h>
#include <rom/gpio.h>
#include <soc/soc.h>
#if __has_include(<soc/interrupts.h>)
#include <soc/interrupts.h>
#endif
#include <esp_idf_version.h>

#if (ESP_IDF_VERSION_MAJOR >= 5) || __has_include(<driver/i2s_types.h>)
#include <driver/i2s_types.h>   // Declares I2S_NUM_0, I2S_NUM_1 (ESP-IDF 5.x / 6.x+)
#else
#include <driver/i2s.h>         // Declares I2S_NUM_0, I2S_NUM_1 (ESP-IDF 4.x)
#endif
#include <soc/i2s_struct.h>     // Declares i2s_dev_t, I2S0, I2S1
#include <soc/i2s_reg.h>        // Declares I2S_OUT_DATA_BURST_EN,


#define DMA_MAX (4096-4)

// The type used for this SoC
#define HUB75_DMA_DESCRIPTOR_T lldesc_t


#if defined (CONFIG_IDF_TARGET_ESP32S2)   
#define ESP32_I2S_DEVICE I2S_NUM_0	
#else
#define ESP32_I2S_DEVICE I2S_NUM_1	
#endif	

//----------------------------------------------------------------------------

i2s_dev_t* getDev();

//----------------------------------------------------------------------------

  class Bus_Parallel16 
  {
  public:
    Bus_Parallel16()
    {

    }

    ~Bus_Parallel16();

    struct config_t
    {
      // max 20MHz (when in 16 bit / 2 byte mode)
      uint32_t bus_freq = 10000000;
      int8_t pin_wr = -1; // 
      int8_t pin_rd = -1;
      int8_t pin_rs = -1;  // D/C
      bool   invert_pclk = false;
      int8_t parallel_width = 16; // do not change
      union
      {
        int8_t pin_data[16];
        struct
        {
          int8_t pin_d0;
          int8_t pin_d1;
          int8_t pin_d2;
          int8_t pin_d3;
          int8_t pin_d4;
          int8_t pin_d5;
          int8_t pin_d6;
          int8_t pin_d7;
          int8_t pin_d8;
          int8_t pin_d9;
          int8_t pin_d10;
          int8_t pin_d11;
          int8_t pin_d12;
          int8_t pin_d13;
          int8_t pin_d14;
          int8_t pin_d15;
        };
      };
    };

    const config_t& config(void) const { return _cfg; }
    void  config(const config_t& config);

    bool init(void) ;
    void release(void) ;

    void enable_double_dma_desc();
    bool allocate_dma_desc_memory(size_t len);

    void create_dma_desc_link(void *memory, size_t size, bool dmadesc_b = false);

    void dma_transfer_start();
    void dma_transfer_stop();

    void set_dma_output_buffer(int buffer_id);
  
  private:

#if !defined(NO_FLIP_BUFFER_WAIT)
    static void IRAM_ATTR on_i2s_eof_isr(void* arg);
#endif

    void _init_pins() { };    

    config_t _cfg;

    bool    _double_dma_buffer  = false;

    uint32_t _dmadesc_count  = 0;   // number of dma decriptors
    uint32_t _dmadesc_last   = 0;

    uint32_t _dmadesc_a_idx  = 0;
    uint32_t _dmadesc_b_idx  = 0;

    HUB75_DMA_DESCRIPTOR_T* _dmadesc_a = nullptr;
    HUB75_DMA_DESCRIPTOR_T* _dmadesc_b = nullptr; 

    volatile i2s_dev_t* _dev = nullptr;

    SemaphoreHandle_t _dma_mutex    = nullptr;
    portMUX_TYPE      _state_lock   = portMUX_INITIALIZER_UNLOCKED;
#if !defined(NO_FLIP_BUFFER_WAIT)
    intr_handle_t     _intr_handle  = nullptr;
    SemaphoreHandle_t _flip_done    = nullptr;
    HUB75_DMA_DESCRIPTOR_T* _pending_tail = nullptr;
#endif
    HUB75_DMA_DESCRIPTOR_T* _active_head  = nullptr;
    bool              _running      = false;

  };
