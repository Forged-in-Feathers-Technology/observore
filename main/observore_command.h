#pragma once
#include <stdbool.h>
#include <stddef.h>

/* One MQTT payload, assembled before it enters the main-loop queue.
 * A rejected fragment discards the entire message. No allocation or parsing
 * occurs in the callback. Call reset on every connection transition. */
#define OBSERVORE_COMMAND_BYTES 256
typedef struct {
    char body[OBSERVORE_COMMAND_BYTES];
    size_t used, total;
} observore_command_rx_t;
void observore_command_reset(observore_command_rx_t *rx);
bool observore_command_fragment(observore_command_rx_t *rx,
    const char *data, size_t length, size_t offset, size_t total,
    bool retained, bool topic_matches);

#include <stdint.h>
typedef enum {
    OBSERVORE_COMMAND_DISMISS,
    OBSERVORE_COMMAND_PREPARE,
    OBSERVORE_COMMAND_CONFIRM,
    OBSERVORE_COMMAND_UNDO
} observore_command_action_t;
typedef struct {
    uint32_t session, sequence, selection, duration_s;
    observore_command_action_t action;
} observore_command_t;
/* Validate decoded fields before accepting a command. Consume the sequence
 * only after enqueue succeeds; a full queue must permit the same request to
 * be retried. Zero IDs are reserved as invalid. */
bool observore_command_valid(const observore_command_t *command,
    uint32_t current_session, uint32_t last_sequence);
