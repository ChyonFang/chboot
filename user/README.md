# Board customization

`chboot_user` builds C sources in this directory. A board can supply strong
definitions for the lifecycle hooks in `chboot_hooks.h`. Register each
nonstandard transport in `chboot_user_register_channels()` with a link and a
protocol descriptor. Keep both descriptors and their contexts valid for the
whole DFU session.

Board options belong in `[user]` in the board configuration. The CH585
board uses `status_led_pin = "PA0"` and `error_led_pin = "PA1"`, encoded as
`CHBOOT_USER_STATUS_LED_PIN = 0x0000U` and `CHBOOT_USER_ERROR_LED_PIN = 0x0001U`.
Port A is zero, port B is one, and the low byte holds the pin index.
The LED hooks use `status_led_active_low` for both outputs. They light the
status LED on entry to waiting, connected, receiving, or upgrading, and
clear the error LED. Progress toggles the status LED, and DFU success
turns it off. Boot or DFU errors light the error LED. Both outputs turn
off before the jump to the application.

The board uses PB16 with an internal pull-up for the active-low DFU
trigger. PB22 is dedicated to the WCH ROM ISP Download button.

## Half-duplex RS-485

`chboot_user_rs485_link()` configures a link descriptor for a board-supplied
UART and driver-enable control. The bus write and read callbacks return a
byte count or a negative error. The drain callback waits for the UART shift
register to become idle and returns zero on success. Bind the resulting
descriptor to `g_chboot_proto_dfu` or `g_chboot_proto_ymodem`.

## Framed protocol

`g_chboot_user_framed_proto` accepts byte-stream requests consisting of a
command byte, a little-endian 16-bit payload length, and the payload. The
receiver returns two bytes per request: the command with bit 7 set, and a
signed 8-bit status from `chboot_error.h`.

| Command | Payload |
| --- | --- |
| `0x01` begin | Nonzero total image length as a little-endian 32-bit integer |
| `0x02` data | 1 to 256 consecutive image bytes |
| `0x03` finish | Empty |
| `0x04` abort | Empty |

Set `framed_uart = true` in `[user]` to bind this protocol to the UART link.
Reserve that UART for the custom protocol by disabling its built-in DFU
binding. The link must have a `max_mtu` of at least two bytes. Send one
request at a time and wait for its status before continuing.

Give each link its own receive context and set the descriptor's `proto_ctx`
to that context. Copying the supplied descriptor alone retains the pointer
to the same static receive context.
