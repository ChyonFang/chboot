#ifndef CHBOOT_EXAMPLE_CONSOLE_EXTENSION_H
#define CHBOOT_EXAMPLE_CONSOLE_EXTENSION_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    void (*write)(const char *text);
    void (*flush)(void);
    void (*prepare_reset)(uint32_t detach_ms);
    void (*cancel_reset)(void);
} chboot_example_console_t;

/* Return true after handling a command. */
bool chboot_example_console_cmd(const chboot_example_console_t *console,
                                unsigned count, char *const args[]);
void chboot_example_console_help(const chboot_example_console_t *console);
/* Return up to 64 characters of space-prefixed key=value fields. */
const char *chboot_example_info_extra(void);

#endif
