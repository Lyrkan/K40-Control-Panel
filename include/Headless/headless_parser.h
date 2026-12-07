#ifndef HEADLESS_PARSER_H
#define HEADLESS_PARSER_H

typedef enum HeadlessActionType {
    HEADLESS_ACTION_TYPE_GRBL = 0,
    HEADLESS_ACTION_TYPE_SETTINGS_SET = 1,
    HEADLESS_ACTION_TYPE_SETTINGS_GET = 2,
    HEADLESS_ACTION_TYPE_STATUS = 3,
    HEADLESS_ACTION_TYPE_RELAYS_SET = 4,
} HeadlessActionType;

void headless_parser_init();
void headless_process_line(char *line);

// The in-flight Grbl command keeps its slot until the TX task has written
// its ACK. These are called only from that task.
bool headless_grbl_ack_is_pending();
bool headless_copy_pending_grbl_ack(int *id, bool *success);
void headless_commit_pending_grbl_ack();

#endif
