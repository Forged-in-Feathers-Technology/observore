#include "observore_command.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    observore_command_rx_t rx;
    observore_command_reset(&rx);
    assert(observore_command_fragment(&rx, "{}", 2, 0, 2, false, true));
    assert(!strcmp(rx.body, "{}"));
    assert(!observore_command_fragment(&rx, "{}", 2, 0, 2, true, true));
    assert(!observore_command_fragment(&rx, "{}", 2, 0, 2, false, false));
    assert(!observore_command_fragment(&rx, "{", 1, 0, 2, false, true));
    assert(observore_command_fragment(&rx, "}", 1, 1, 2, false, false));
    assert(!strcmp(rx.body, "{}"));
    assert(!observore_command_fragment(&rx, "}", 1, 1, 2, false, false));
    assert(!observore_command_fragment(&rx, "{", 1, 0, 3, false, true));
    assert(!observore_command_fragment(&rx, "}", 1, 2, 3, false, false));
    assert(!observore_command_fragment(&rx, "}", 1, 1, 3, false, false));
    assert(!observore_command_fragment(&rx, "{", 1, 0, 2, false, true));
    assert(!observore_command_fragment(&rx, "}", 1, 1, 3, false, false));
    assert(!observore_command_fragment(&rx, "x", 1, 0, OBSERVORE_COMMAND_BYTES, false, true));
    assert(!observore_command_fragment(&rx, "\0", 1, 0, 1, false, true));
    assert(!observore_command_fragment(&rx, "x", 1, (size_t)-1, 1, false, true));
    assert(!observore_command_fragment(&rx, "{", 1, 0, 2, false, true));
    observore_command_reset(&rx);
    assert(!observore_command_fragment(&rx, "}", 1, 1, 2, false, false));
    observore_command_t c = {.session = 12, .sequence = 1, .selection = 3,
        .duration_s = 3600, .action = OBSERVORE_COMMAND_DISMISS};
    assert(observore_command_valid(&c, 12, 0));
    assert(!observore_command_valid(&c, 13, 0));
    assert(!observore_command_valid(&c, 12, 1));
    assert(!observore_command_valid(&c, 12, 2));
    c.duration_s = 1;
    assert(!observore_command_valid(&c, 12, 0));
    c.duration_s = 900;
    assert(observore_command_valid(&c, 12, 0));
    c.duration_s = 28800;
    assert(observore_command_valid(&c, 12, 0));
    c.action = OBSERVORE_COMMAND_UNDO;
    assert(!observore_command_valid(&c, 12, 0));
    c.duration_s = 0;
    assert(observore_command_valid(&c, 12, 0));
    c.selection = 0;
    assert(!observore_command_valid(&c, 12, 0));
    c.selection = 3;
    c.action = (observore_command_action_t)99;
    assert(!observore_command_valid(&c, 12, 0));
    assert(!observore_command_valid(NULL, 12, 0));
    puts("command fragment and validation tests passed");
}
