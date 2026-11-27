/*-
 * Copyright (c) 2015, 2017 Nils Eilers. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED
 * TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

// If nonzero, output all bus data
#define DEBUG_BUS_DATA 1

// Ratio of bus interactions / other actions
#define BUS_RATIO 255


#include "config.h"

#include <avr/io.h>
#include <avr/pgmspace.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

#include "uart.h"
#include "buffers.h"
#include "d64ops.h"
#include "diskchange.h"
#include "diskio.h"
#include "doscmd.h"
#include "fatops.h"
#include "fileops.h"
#include "filesystem.h"
#include "led.h"
#include "bus.h"
#include "fastloader.h"
#include "errormsg.h"
#include "ctype.h"
#include "display.h"
#include "system.h"
#include "lcd.h"
#include "timer.h"
#include "menu.h"
#include "eeprom-conf.h"
#include "multidrive.h"

// -------------------------------------------------------------------------
//  Global variables
// -------------------------------------------------------------------------

volatile bool ieee488_TE75160;                  // direction set for data lines
volatile bool ieee488_TE75161;                  // direction set for ctrl lines
volatile bool ieee488_ATN_received;             // ATN interrupt sets this to true


#define PRESERVE_CURRENT_DIRECTORY      1
#define CHANGE_TO_ROOT_DIRECTORY        0

#define TE_LISTEN       0
#define TE_TALK         1

#define DC_BUSMASTER    0
#define DC_DEVICE       1

// Upper three bit commands with attached device number
#define IEEE_LISTEN      0x20    // 0x20 - 0x3E
#define IEEE_UNLISTEN    0x3F
#define IEEE_TALK        0x40    // 0x40 - 0x5E
#define IEEE_UNTALK      0x5F

// Upper four bit commands with attached secondary address
#define IEEE_SECONDARY   0x60
#define IEEE_CLOSE       0xE0
#define IEEE_OPEN        0xF0


static uint8_t ieee488_ListenActive;     // device number
static uint8_t ieee488_TalkingDevice;    // device number if we are talker
static bool    command_received;
static bool    open_active;
static uint8_t open_sa;
static bool    ieee488_IFCreceived;


// ieee488_RxByte return values:
enum {
  RX_DATA,                              // byte received, EOI not set
  RX_EOI,                               // byte received, EOI set
  RX_ATN,                               // aborted by ATN
  RX_IFC                                // aborted by IFC
};

// listen_loop actions:
enum {
  LL_RECEIVE,                           // received data or command byte
  LL_OPEN,                              // received character for OPEN Filename
};


uint8_t ieee488_ListenIsActive(void);
uint8_t ieee488_RxByte(char *c);
void    ieee488_BusIdle(void);
void    ieee488_CtrlPortsTalk(void);    // Switch bus driver to talk mode
void    ieee488_CtrlPortsListen(void);  // Switch bus driver to listen mode

static inline void ieee488_SetEOI(bool x);
static inline void ieee488_SetDAV(bool x);
static inline void ieee488_SetNDAC(bool x);
static inline void ieee488_SetNRFD(bool x);


/* --------------------------------------------------------------------------------------
   IFC handling

   There are three different cases:

   1) the IFC line is completely ignored for devices where it is not
      attached to the controller
   2) the IFC line is monitored and used to reset things
   3) Special case for the old petSD: the controller is short of availabe
      input lines so we check first if the ENC28J60 ethernet controller is
      available. If not, we use a signal line for IFC that would have been
      used for the ethernet controller otherwise. If the ethernet
      controller is available, IFC is ignored
*/


// Special case for old petSD:

#ifdef SAME_PORT_FOR_IFC_AND_ENC28J60_ETINT
#include "enc28j60.h"

bool have_enc28j60;

void ieee488_InitIFC(void) {
  // Try to read ENC28J60's die revision to detect the chip
  // If it's not present, use port for IFC line instead of ETINT
  uint8_t revision = enc28j60_read(EREVID);
  uart_puts_P(PSTR("ENC28J60 REVID: "));
  uart_puthex(revision);
  uart_puts_P(PSTR(", IFC "));
  if (revision == 0 || revision == 0xFF) {
    have_enc28j60= false;
    IEEE_DDR_IFC &= ~_BV(IEEE_PIN_IFC);         // IFC as input
    IEEE_PORT_IFC |= _BV(IEEE_PIN_IFC);         // enable pull-up
    uart_puts_P(PSTR("en"));
  } else {
    have_enc28j60= true;
    uart_puts_P(PSTR("dis"));
  }
  uart_puts_P(PSTR("abled\r\n"));
}


uint8_t ieee488_IFC(void) {
  if (have_enc28j60)
    return 0xFF;
  else
    return IEEE_INPUT_IFC & _BV(IEEE_PIN_IFC);
}


bool ieee488_CheckIFC(void) {
  if (have_enc28j60) return false;
  if (ieee488_IFC()) return false;
  ieee488_IFCreceived = true;
  return true;
}
#else

// IFC available and attached to the controller:

#ifdef IEEE_INPUT_IFC
static inline void ieee488_InitIFC(void) {
  IEEE_DDR_IFC &= ~_BV(IEEE_PIN_IFC);           // IFC as input
  IEEE_PORT_IFC |= _BV(IEEE_PIN_IFC);           // enable pull-up
}

static inline uint8_t ieee488_IFC(void) {
  return IEEE_INPUT_IFC & _BV(IEEE_PIN_IFC);
}


static inline bool ieee488_CheckIFC(void) {
  if (ieee488_IFC()) return false;
  ieee488_IFCreceived = true;
  return true;
}
#else

// IFC not attached, ignored:

static inline void ieee488_InitIFC(void) {}

static inline uint8_t ieee488_IFC(void) {
  return 0xFF;
}


static inline bool ieee488_CheckIFC(void) {
  return false;
}
#endif // #ifdef IEEE_INPUT_IFC
#endif // #ifdef SAME_PORT_FOR_IFC_AND_ENC28J60_ETINT

// --------------------------------------------------------------------------------------

static inline uint8_t ieee488_ATN(void)  { return IEEE_INPUT_ATN  & _BV(IEEE_PIN_ATN);  }
static inline uint8_t ieee488_NDAC(void) { return IEEE_INPUT_NDAC & _BV(IEEE_PIN_NDAC); }
static inline uint8_t ieee488_NRFD(void) { return IEEE_INPUT_NRFD & _BV(IEEE_PIN_NRFD); }
static inline uint8_t ieee488_DAV(void)  { return IEEE_INPUT_DAV  & _BV(IEEE_PIN_DAV);  }
static inline uint8_t ieee488_EOI(void)  { return IEEE_INPUT_EOI  & _BV(IEEE_PIN_EOI);  }

static inline void ieee488_SetEOI(bool x) {
  // bus driver changes flow direction of EOI from transmit
  // to receive on ATN, so simulate OC output here
  if (x) {
    IEEE_PORT_EOI |=  _BV(IEEE_PIN_EOI);        // enable pull-up for EOI
    IEEE_DDR_EOI  &= ~_BV(IEEE_PIN_EOI);        // EOI as input
  } else {
    IEEE_PORT_EOI &= ~_BV(IEEE_PIN_EOI);        // EOI = 0
    IEEE_DDR_EOI  |=  _BV(IEEE_PIN_EOI);        // EOI as output
  }
}


/* --------------------------------------------------------------------------------------
   IEEE-488 bus data lines

   The data lines should attach 1:1 to a port of the controller.

   Unfortunately, this is not possible on the petSD+ because pin D7 is used
   as analog input.

   Either way, IEEE_D_DDR is always defined. If IEEE_PIN_D7 is defined, D7
   is used for the analog input and handled separetely.
*/

static inline uint8_t ieee488_Data(void);
static inline void ieee488_SetData(uint8_t data);
static inline void ieee488_DataListen(void);
static inline void ieee488_DataTalk(void);

#ifdef IEEE_PIN_D7
static inline void ieee488_SetData(uint8_t data) {
  IEEE_D_PORT &= 0b10000000;
  IEEE_D_PORT |= (~data) & 0b01111111;
  if (data & 128) IEEE_PORT_D7 &= ~_BV(IEEE_PIN_D7);
  else            IEEE_PORT_D7 |=  _BV(IEEE_PIN_D7);
}

static inline uint8_t ieee488_Data(void) {
   uint8_t data = IEEE_D_PIN;
   if (bit_is_set(IEEE_INPUT_D7, IEEE_PIN_D7))
      data |= 0b10000000;
   else
      data &= 0b01111111;
   return ~data;
}

static inline void ieee488_DataListen(void) {
  IEEE_D_DDR &= 0b10000000;             // data lines as input
  IEEE_DDR_D7 &= ~_BV(IEEE_PIN_D7);
  ieee488_TE75160 = TE_LISTEN;
}


static inline void ieee488_DataTalk(void) {
  IEEE_D_PORT |= 0b01111111;            // release data lines
  IEEE_D_DDR  |= 0b01111111;            // data lines as output
  IEEE_PORT_D7 |= _BV(IEEE_PIN_D7);
  IEEE_DDR_D7  |= _BV(IEEE_PIN_D7);
  ieee488_TE75160 = TE_TALK;
}
#else
static inline uint8_t ieee488_Data(void)            { return ~IEEE_D_PIN;  }
static inline void    ieee488_SetData(uint8_t data) { IEEE_D_PORT = ~data; }


static inline void ieee488_DataListen(void) {
  IEEE_D_DDR  = 0x00;                   // data lines as input
  ieee488_TE75160 = TE_LISTEN;
}


static inline void ieee488_DataTalk(void) {
  IEEE_D_PORT = 0xFF;                   // release data lines
  IEEE_D_DDR  = 0xFF;                   // data lines as output
  ieee488_TE75160 = TE_TALK;
}
#endif // #ifdef IEEE_PIN_D7

/* --------------------------------------------------------------------------------------
   DC (direction control) is an input of the IEEE-488 bus drivers that is
   set dependent on whether the unit is a bus master or a device.

   DC is attached to the controller on the old petSD but not on the newer
   petSD+ where it is tied to a static level because any petSD is always
   a device only but never a bus master.
*/

#ifdef IEEE_PORT_DC
static inline void ieee488_InitDC(void) {
  IEEE_DDR_DC |= _BV(IEEE_PIN_DC);      // DC as output
}


static inline void ieee488_SetDC(bool x) {
  if (x)
    IEEE_PORT_DC |=  _BV(IEEE_PIN_DC);
  else
    IEEE_PORT_DC &= ~_BV(IEEE_PIN_DC);
}

#else
static inline void ieee488_InitDC(void)  {}
static inline void ieee488_SetDC(bool x) {(void)x;}
#endif

// --------------------------------------------------------------------------------------

static inline void ieee488_SetNDAC(bool x) {
  if (x)
    IEEE_PORT_NDAC |=  _BV(IEEE_PIN_NDAC);
  else
    IEEE_PORT_NDAC &= ~_BV(IEEE_PIN_NDAC);
}


static inline void ieee488_SetNRFD(bool x) {
  if (x)
    IEEE_PORT_NRFD |=  _BV(IEEE_PIN_NRFD);
  else
    IEEE_PORT_NRFD &= ~_BV(IEEE_PIN_NRFD);
}


static inline void ieee488_SetDAV(bool x) {
  if (x)
    IEEE_PORT_DAV |=  _BV(IEEE_PIN_DAV);
  else
    IEEE_PORT_DAV &= ~_BV(IEEE_PIN_DAV);
}


static inline void ieee488_SetTE(bool x) {
  if (x)
    IEEE_PORT_TE |=  _BV(IEEE_PIN_TE);
  else
    IEEE_PORT_TE &= ~_BV(IEEE_PIN_TE);
}

void ieee488_CtrlPortsListen(void) {
  IEEE_DDR_EOI &= ~_BV(IEEE_PIN_EOI);           // EOI  as input
  IEEE_DDR_DAV &= ~_BV(IEEE_PIN_DAV);           // DAV  as input
  ieee488_SetTE(TE_LISTEN);
  IEEE_DDR_NDAC |= _BV(IEEE_PIN_NDAC);          // NDAC as output
  IEEE_DDR_NRFD |= _BV(IEEE_PIN_NRFD);          // NRFD as output
  ieee488_TE75161 = TE_LISTEN;
}


void ieee488_CtrlPortsTalk(void) {
  IEEE_DDR_NDAC &= ~_BV(IEEE_PIN_NDAC);         // NDAC as input
  IEEE_DDR_NRFD &= ~_BV(IEEE_PIN_NRFD);         // NRFD as input
  IEEE_PORT_DAV |= _BV(IEEE_PIN_DAV);           // DAV high
  IEEE_PORT_EOI |= _BV(IEEE_PIN_EOI);           // EOI high
  ieee488_SetTE(TE_TALK);                       // TE=1 (talk)
  IEEE_DDR_DAV |= _BV(IEEE_PIN_DAV);            // DAV as output
  IEEE_DDR_EOI |= _BV(IEEE_PIN_EOI);            // EOI as output
  ieee488_TE75161 = TE_TALK;
}

// ATN via INT0 interrupt
static inline void ieee488_EnableAtnInterrupt(void) {
  EIMSK |= _BV(INT0);
}


static inline void ieee488_DisableAtnInterrupt(void) {
  EIMSK &= ~_BV(INT0);
}


static inline void ieee488_InitAtnInterrupt(void) {
  IEEE_DDR_ATN &= ~_BV(IEEE_PIN_ATN);   // ATN as input
  IEEE_PORT_ATN |= _BV(IEEE_PIN_ATN);   // Enable pull-up for ATN
  ieee488_DisableAtnInterrupt();
  EICRA &= ~_BV(ISC00);                 // interrupt on falling edge of ATN
  EICRA |=  _BV(ISC01);
  ieee488_EnableAtnInterrupt();
}


// TE=0: listen mode, TE=1: talk mode
volatile bool ieee488_TE75160; // bus driver for data lines
volatile bool ieee488_TE75161; // bus driver for control lines

void ieee488_BusIdle(void) {
  if (ieee488_TE75161 != TE_LISTEN)             // Assert listen mode
    ieee488_CtrlPortsListen();
  ieee488_SetNDAC(1);                           // NDAC high
  ieee488_SetNRFD(1);                           // NRFD high
  if (ieee488_TE75160 != TE_LISTEN)
    ieee488_DataListen();
  uart_puts_P(PSTR("idle\r\n"));
}


/* Release the bus unless a new ATN cycle has begun. The ATN interrupt has
 * then already pulled NRFD (and set up listen mode); releasing NRFD/NDAC now
 * would let the controller see no device for a moment and report
 * ?DEVICE NOT PRESENT (seen when the PET addressed the drive again while a
 * U1 command was still being processed). The ATN interrupt is held off
 * during the check, so it cannot slip in between. */
static void ieee488_BusIdleUnlessAtn(void) {
  ieee488_DisableAtnInterrupt();
  if (!ieee488_ATN_received)
    ieee488_BusIdle();
  ieee488_EnableAtnInterrupt();
}


void ieee488_BusSleep(bool sleep) {
  if (sleep) {
    ieee488_DisableAtnInterrupt();
    ieee488_BusIdle();
    set_dirty_led(1);
  } else {
    ieee488_EnableAtnInterrupt();
    update_leds();
  }
}


/* Please note that the init-code is spread across two functions:
   ieee488_Init() follows below, but in src/avr/arch-config.h there
   is ieee_interface_init() also, which is called by bus_interface_init()
   from main().
*/
void ieee488_Init(void) {
  ieee488_ListenActive = ieee488_TalkingDevice = open_sa = 0;
  command_received = open_active = false;
  device_hw_address_init();
  device_address = device_hw_address();
  ieee488_InitDC();
  ieee488_SetDC(DC_DEVICE);
  IEEE_DDR_TE  |= _BV(IEEE_PIN_TE);             // TE  as output
  IEEE_DDR_ATN &= ~_BV(IEEE_PIN_ATN);           // ATN as input
  ieee488_DataListen();
  ieee488_CtrlPortsListen();
  ieee488_BusIdle();
  ieee488_InitAtnInterrupt();
}


uint8_t ieee488_RxByte(char *c) {
  uint8_t eoi = RX_DATA;

  do {
    ieee488_SetNRFD(1);
    ieee488_SetNDAC(0);
    if (ieee488_TE75160 != TE_LISTEN)
      ieee488_DataListen();
    do {
      if (ieee488_ATN_received) return RX_ATN;  // ATN became low, abort
      if (ieee488_CheckIFC())   return RX_IFC;
    } while (ieee488_DAV());                    // Wait for DAV low
    // DAV is now low, NDAC must be high in max. 64 ms
    ieee488_SetNRFD(0);
    if (!ieee488_EOI())
      eoi = RX_EOI;
    *c = ieee488_Data();
  } while (ieee488_DAV());              // If DAV is high again, we've
                                        // seen only a glitch
  ieee488_SetNDAC(1);

  do {
    if (ieee488_ATN_received) return RX_ATN;
    if (ieee488_CheckIFC())   return RX_IFC;
  } while (!ieee488_DAV());             // wait for DAV high

  ieee488_SetNDAC(0);
  return eoi;
}


void RxChar(char c) {
  // Receive commands and filenames
  if (command_length < CONFIG_COMMAND_BUFFER_SIZE)
    command_buffer[command_length++] = c;
}



static void ieee488_IgnoreBytes(void) {
  // Fetch and ignore bytes in case of errors while saving
  uint8_t BusSignals;
  char c;

  uart_puts_P(PSTR("Ignoring data\n"));
  do {
    BusSignals = ieee488_RxByte(&c);
  } while ((BusSignals != RX_ATN) && (BusSignals != RX_IFC));
}


void ieee488_ListenLoop(uint8_t action, uint8_t sa) {
  char    c;
  uint8_t BusSignals;
  buffer_t *buf;

  buf = find_buffer(sa);
  // Abort if there is no buffer or it's not open for writing
  // and it isn't an OPEN command
  if ((buf == NULL || !buf->write) && (action != LL_OPEN)) {
    uart_puts_P(PSTR("LLabort\n"));
    ieee488_IgnoreBytes();
    return;
  }

  if (sa == 15)
    command_received = true;

  printf("LL %d\r\n", sa);

  for (;;) {
    BusSignals = ieee488_RxByte(&c);  // Read byte from IEEE bus

    if (BusSignals == RX_ATN || BusSignals == RX_IFC)
      return; // ATN received, abort
    if (ieee488_CheckIFC()) return;

    if (action == LL_OPEN || command_received) {
      RxChar(c);
      continue;
    }

    // Flush buffer if full
    if (buf->mustflush) {
      if (buf->refill(buf)) {
        uart_puts_P(PSTR("refill abort\r\n"));
        ieee488_IgnoreBytes();
        return;
      }
      // Search the buffer again,
      // it can change when using large buffers
      buf = find_buffer(sa);
    }

    buf->data[buf->position] = c;
    mark_buffer_dirty(buf);

#if DEBUG_BUS_DATA
    uart_puthex(c); uart_putc(' ');
#endif

    if (buf->lastused < buf->position) buf->lastused = buf->position;
    buf->position++;

    // Mark buffer for flushing if position wrapped
    if (buf->position == 0) buf->mustflush = 1;

    // REL files must be syncronized on EOI
    if (buf->recordlen && BusSignals == RX_EOI) {
      if (buf->refill(buf)) {
        uart_puts_P(PSTR("refill abort2\r\n"));
        ieee488_IgnoreBytes();
        return;
      }
    }
  }
}


void ieee488_TalkLoop(uint8_t sa) {
  int  c;
  bool LastByte;
  buffer_t *buf;

  // This function returns immediately on ATN low.
  // The ATN interrupt routine will handle the IEEE ports then
  // and here's nothing left to do.

  buf = find_buffer(sa);
  if (buf == NULL) {
    uart_puts_P(PSTR("T0\r\n"));
    ieee488_BusIdle();
    return;
  }

  ieee488_CtrlPortsTalk();              // Set hardware to TALK mode

  while (buf->read) {
    do {
      if (ieee488_CheckIFC()) return;   // IFC received, abort
      ieee488_SetDAV(1);                // Release DAV and EOI
      ieee488_SetEOI(1);
      while (ieee488_NDAC()) {          // Wait for NDAC low
        if (ieee488_ATN_received) {
          uart_puts_P(PSTR("T1\r\n"));
          ieee488_BusIdleUnlessAtn();
          return;
        }
        if (ieee488_CheckIFC()) return;
      }
      while (!ieee488_NRFD()) {         // Wait for NRFD high
        if (ieee488_ATN_received) {
          uart_puts_P(PSTR("T2\r\n"));
          return;
        }
        if (ieee488_CheckIFC()) return;
      }

      // Fetch preloaded byte within less than 64 ms
      LastByte = (buf->position == buf->lastused);
      c = buf->data[buf->position];

      if (ieee488_NDAC() || ieee488_ATN_received) {   // NDAC must stay low
        uart_puts_P(PSTR("T3\r\n"));
        ieee488_BusIdleUnlessAtn();
        return;
      }

      ieee488_SetEOI(LastByte && buf->sendeoi ? 0 : 1);

      if (ieee488_TE75160 != TE_TALK)
        ieee488_DataTalk();
      ieee488_SetData(c);
      if (ieee488_NDAC() || ieee488_ATN_received) {
        uart_puts_P(PSTR("T4\r\n"));
        return;
      }
      ieee488_SetDAV(0);                // Say data valid

      // Wait for NRFD low, NDAC must stay low.
      // A listener pulls NRFD low before it releases NDAC. NDAC high is
      // only an error if NRFD is still high when read again afterwards:
      // an interrupt between the two reads (the timer interrupt takes
      // about 40 us) otherwise makes an accepted byte look like an
      // error, the transfer is aborted and the computer hangs at LOADING.
      while (ieee488_NRFD()) {
        if ((ieee488_NDAC() && ieee488_NRFD()) || ieee488_ATN_received) {
          ieee488_SetDAV(1);
          ieee488_SetEOI(1);            // Release DAV and EOI
          uart_puts_P(PSTR("T5\r\n"));
          ieee488_BusIdleUnlessAtn();
          return;
        }
        if (ieee488_CheckIFC()) return;
      }

      while (!ieee488_NDAC()) {         // Wait for NDAC high
        if (ieee488_ATN_received) {
          ieee488_SetDAV(1);
          ieee488_SetEOI(1);            // Release DAV and EOI
          uart_puts_P(PSTR("T6\r\n"));
          return;
        }
        if (ieee488_CheckIFC()) return;
      }

      // Listeners have received our byte

#if DEBUG_BUS_DATA
      uart_puthex(c); uart_putc(' ');
#endif

    } while (buf->position++ < buf->lastused);

    // PET/CBM-II wait here without timeout until DAV=1
    // Perfect for flushing buffers without hurry

    uart_puts_P(PSTR("T7\r\n"));

    if (buf->sendeoi && sa != 15 && !buf->recordlen &&
        buf->refill != directbuffer_refill) {
      buf->read = 0;
      ieee488_SetDAV(1);
      ieee488_SetEOI(1);                // Release DAV and EOI
      uart_puts_P(PSTR("T8\r\n"));
      break;
    }

    if (buf->refill(buf)) {             // Refill buffer
      ieee488_SetDAV(1);
      ieee488_SetEOI(1);                // Release DAV and EOI
      uart_puts_P(PSTR("T9\r\n"));
      return;
    }

    // Search the buffer again, it can change when using large buffers
    buf = find_buffer(sa);
  }

  uart_puts_P(PSTR("TA\r\n"));
}


void ieee488_Unlisten(void) {
  uart_puts_P(PSTR("ULN\r\n"));
  ieee488_BusIdle();

  // If we received a command or a file name to open, process it now
  if (command_received) {
    parse_doscommand();
  } else if (open_active) {
    datacrc = 0xffff;                   // filename in command buffer
    file_open(open_sa);
  }
  ieee488_ListenActive = command_received = open_active = false;
  command_length = 0;

  // Clean up unused buffers like the IEC code does after every
  // command, e.g. the one a failed directory open leaves behind
  free_multiple_buffers(FMB_UNSTICKY);

  // Write changed BAM sectors of disk images to the card
  d64_bam_commit();
}


void ieee488_Untalk(void) {
  uart_puts_P(PSTR("UTK\r\n"));
  ieee488_BusIdle();
  ieee488_TalkingDevice = 0;            // we don't talk any more
}


void ieee488_ProcessIFC(void) {
  ieee488_IFCreceived = false;
  uart_puts_P(PSTR("\r\nIFC\r\n"));
  free_multiple_buffers(FMB_USER_CLEAN);
  ieee488_Init();
  read_configuration();
  lcd_clear();
  lcd_puts_P(PSTR("IFC: interface clear"));
  set_error(ERROR_DOSVERSION);
  while(!ieee488_IFC());
  lcd_draw_screen(SCRN_STATUS);
}


void handle_ieee488(void) {
  uint8_t cmd, cmd3, cmd4;              // Received IEEE-488 command byte
  uint8_t Device;                       // device number from cmd byte
  uint8_t sa;                           // secondary address from cmd byte
  uint8_t dev;                          // index of the addressed device

  // If IFC was received during last iteration, reset bus interface now
  if (ieee488_IFCreceived || ieee488_CheckIFC()) ieee488_ProcessIFC();

  // Return to scheduler if ATN is inactive
  if (!ieee488_ATN_received) return;

  // Reset ATN received flag
  ieee488_ATN_received = false;

  // ATN interrupt routine switched to LISTEN mode, released NDAC
  // and pulled NRFD low. We can wait here any time long until we
  // release NRFD.

  for (;;) {

    // Fetch all commands sent in the same ATN-low-cycle

    ieee488_SetNDAC(0);
    ieee488_SetNRFD(1);                   // Say ready for data
    if (ieee488_TE75160 != TE_LISTEN) ieee488_DataListen();

    while (ieee488_DAV()) {               // Wait for DAV low
      if (ieee488_ATN_received ||         // new ATN cycle?
          ieee488_ATN()        ||         // ATN cycle aborted?
          ieee488_CheckIFC())             // interface clear?
      {
         // Bus Idle if we're neither listener nor talker - but not when a
         // new ATN cycle has started, its acknowledge must stay on the bus
         if (!ieee488_ListenActive && (ieee488_TalkingDevice == 0)) {
           ieee488_BusIdleUnlessAtn();
         }
         return;
      }
    }


    ieee488_SetNRFD(0);                   // Say not ready for data
    cmd = ieee488_Data();
    ieee488_SetNDAC(1);                   // Say data accepted
    while (!ieee488_DAV()) {              // Wait for DAV high
      if (ieee488_ATN_received ||         // new ATN cycle?
          ieee488_CheckIFC())             // interface clear?
      {
         return;
      }
      // ATN cycle aborted? Only if DAV is still low: an interrupt (the
      // timer ISR takes about 38 us) can delay this loop until the
      // controller has released DAV *and* ATN after the last command
      // byte. That byte (often the secondary address after TALK or
      // LISTEN) is complete and must still be processed.
      if (ieee488_ATN() && !ieee488_DAV())
         return;
    }

    cmd3   = cmd & 0b11100000;
    cmd4   = cmd & 0b11110000;
    Device = cmd & 0b00011111;
    sa     = cmd & 0b00001111;

    uart_puthex(cmd); uart_putc(' ');

    if (cmd == IEEE_UNLISTEN)             // UNLISTEN
      ieee488_Unlisten();
    else if (cmd == IEEE_UNTALK)          // UNTALK
      ieee488_Untalk();
    else if (cmd3 == IEEE_LISTEN) {       // LISTEN
      if ((dev = md_find(Device)) != MD_NO_DEVICE) {
        md_select(dev);
        uart_puts_P(PSTR("LSN\r\n"));
        ieee488_ListenActive = Device;
        // Override talk state because we can't be
        // listener and talker at the same time
        ieee488_TalkingDevice = 0;
      }
    } else if (cmd3 == IEEE_TALK) {       // TALK
      if ((dev = md_find(Device)) != MD_NO_DEVICE) {
        md_select(dev);
        uart_puts_P(PSTR("TLK\r\n"));
        ieee488_TalkingDevice = Device;
        // Override listen state because we can't be
        // listener and talker at the same time
        ieee488_ListenActive = false;
      }
    } else if (cmd4 == IEEE_SECONDARY) {  // DATA
      while (!ieee488_ATN());             // Wait for ATN high
      if (ieee488_ListenActive) {
        printf("DTA L %d\r\n", sa);
        ieee488_ListenLoop(LL_RECEIVE, sa);
      } else if (ieee488_TalkingDevice) {
        printf("DTA T %d\r\n", sa);
        ieee488_TalkLoop(sa);
      }
    } else if (cmd4 == IEEE_CLOSE) {      // CLOSE
      if (ieee488_ListenActive) {
        printf("CLO %d\r\n", sa);
        if (sa == 15) {
          free_multiple_buffers(FMB_DEV_USER_CLEAN);
          ieee488_TalkingDevice = 0;
        } else {
          buffer_t *buf;
          buf = find_buffer(sa);
          if (buf != NULL) {
            buf->cleanup(buf);
            free_buffer(buf);
          }
        }
        d64_bam_commit();
      }
    } else if (cmd4 == IEEE_OPEN) {       // OPEN
      while (!ieee488_ATN())              // Wait for ATN high
        if (ieee488_CheckIFC()) return;
      if (ieee488_ListenActive) {
        printf("OPN %d\r\n", sa);
        open_active = true;
        open_sa = sa;
        ieee488_ListenLoop(LL_OPEN, sa);
      }
    } else {
      uart_puts_P(PSTR("UKN\r\n"));
    }
  }
}


void handle_card_changes(void) {
#ifdef HAVE_HOTPLUG
  if (disk_state != DISK_OK) {
    set_busy_led(1);
    // If the disk was changed the buffer contents are useless
    if (disk_state == DISK_CHANGED || disk_state == DISK_REMOVED) {
      free_multiple_buffers(FMB_ALL);
      // FIXME change_init();
      filesystem_init(CHANGE_TO_ROOT_DIRECTORY);
    } else {
      // Disk state indicated an error, try to recover by initialising
      filesystem_init(PRESERVE_CURRENT_DIRECTORY);
    }
#ifdef CONFIG_MULTIDRIVE
    // The addressed device is not on the new card: forget the
    // pending command and stop listening or talking for it
    if (md_device_lost &&
        (ieee488_ListenActive || ieee488_TalkingDevice)) {
      ieee488_ListenActive = ieee488_TalkingDevice = 0;
      command_received = open_active = false;
      command_length = 0;
    }
    if (md_layout_changed) {
      md_layout_changed = 0;
      lcd_refresh();
    }
#endif
  }
#endif
}


void ieee_mainloop(void) {
  ieee488_InitIFC();
  set_error(ERROR_DOSVERSION);
  for (;;) {
    for (uint8_t i = BUS_RATIO; i != 0; i--) handle_ieee488();
    // We are allowed to do here whatever we want for any time long
    // as long as the ATN interrupt stays enabled
    handle_card_changes();
    handle_lcd();
    if (handle_buttons()) break; // switch to IEC bus?
  }
}

