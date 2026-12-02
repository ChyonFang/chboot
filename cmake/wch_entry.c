#include "chboot_core.h"
#include "chboot_port.h"

int main(void)
{
    (void)chboot_main();
    chboot_port_system_reset();
    for (;;) {
    }
}
