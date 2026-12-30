#include "observore_command.h"
#include <string.h>

void observore_command_reset(observore_command_rx_t *rx)
{
    memset(rx, 0, sizeof(*rx));
}

bool observore_command_fragment(observore_command_rx_t *rx,
    const char *data, size_t length, size_t offset, size_t total,
    bool retained, bool topic_matches)
{
    if (offset == 0) observore_command_reset(rx);
    if (retained || !data || !length || !total ||
        total >= sizeof(rx->body) || offset > total || length > total - offset ||
        memchr(data, '\0', length) ||
        (offset == 0 ? !topic_matches :
         (!rx->total || rx->total != total || rx->used != offset))) {
        observore_command_reset(rx);
        return false;
    }
    if (offset == 0) rx->total = total;
    memcpy(rx->body + offset, data, length);
    rx->used = offset + length;
    if (rx->used != total) return false;
    rx->body[total] = '\0';
    rx->used = rx->total = 0;
    return true;
}

bool observore_command_valid(const observore_command_t *command,
    uint32_t current_session, uint32_t last_sequence)
{
    if (!command || !current_session || command->session != current_session ||
        !command->selection || !command->sequence ||
        command->sequence <= last_sequence) return false;
    switch (command->action) {
        case OBSERVORE_COMMAND_DISMISS:
            return command->duration_s == 900 || command->duration_s == 3600 ||
                   command->duration_s == 28800;
        case OBSERVORE_COMMAND_PREPARE:
        case OBSERVORE_COMMAND_CONFIRM:
        case OBSERVORE_COMMAND_UNDO:
            return command->duration_s == 0;
        default:
            return false;
    }
}
