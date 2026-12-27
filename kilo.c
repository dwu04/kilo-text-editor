#define _DEFAULT_SOURCE
#define _BSD_SOURCE
#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define CRLF "\r\n"
#define CTRL_KEY(key) ((key) & 0x1f)
#define HL_HIGHLIGHT_NUMBERS (1 << 0)
#define HL_HIGHLIGHT_STRINGS (1 << 1)
#define HLDB_ENTRIES (sizeof(HLDB) / sizeof(HLDB[0]))
#define TAB_STOP 8
#define QUIT_TIMES 2

enum editor_hl {
    HL_NORMAL = 0,
    HL_COMMENT,
    HL_ML_COMMENT,
    HL_KW1,
    HL_KW2,
    HL_STRING,
    HL_NUMBER,
    HL_MATCH
};

struct editor_syntax {
    char* filetype;
    char** filematch;
    char** keywords;
    char* singleline_comment_start;
    char* multiline_comment_start;
    char* multiline_comment_end;

    int flags;
};

struct editor_row {
    int idx;
    int size;
    char* chars;

    char* render;
    int rsize;

    unsigned char* hl;
    int hl_open_comment;
};

struct editor_config {
    char* file_name;

    int cursor_x;
    int cursor_y;

    int render_x;

    int screen_rows;
    int screen_cols;

    int row_off;
    int col_off;

    int num_rows;
    int dirty;

    struct termios original_termios_p;
    struct editor_row* e_rows;
    struct editor_syntax* syntax;
} e_config;

char* C_HL_extensions[] = {".c", ".h", ".cpp", NULL};
char* C_HL_keywords[] = {"switch",    "if",      "while",   "for",    "break",
    "continue",  "return",  "else",    "struct", "union",
    "typedef",   "static",  "enum",    "class",  "case",

    "int|",      "long|",   "double|", "float|", "char|",
    "unsigned|", "signed|", "void|",   NULL};

struct editor_syntax HLDB[] = {
    {"c", C_HL_extensions, C_HL_keywords, "//", "/*", "*/",
        HL_HIGHLIGHT_NUMBERS | HL_HIGHLIGHT_STRINGS},
};

void program_exit(const char* function_name) {
    write(STDOUT_FILENO, "\x1b[2J", 4);
    write(STDOUT_FILENO, "\x1b[H", 3);

    perror(function_name);
    exit(EXIT_FAILURE);
}

void disable_raw_mode(void) {
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &e_config.original_termios_p) == -1) {
        program_exit("tcsetattr");
    }
}

void enable_raw_mode(void) {
    if (tcgetattr(STDIN_FILENO, &e_config.original_termios_p) == -1) {
        program_exit("tcgetattr");
    }

    struct termios new_termios_p = e_config.original_termios_p;

    new_termios_p.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    new_termios_p.c_oflag &= ~OPOST;
    new_termios_p.c_cflag |= CS8;
    new_termios_p.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    new_termios_p.c_cc[VMIN] = 0;
    new_termios_p.c_cc[VTIME] = 1;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &new_termios_p) == -1) {
        program_exit("tcsetattr");
    }

    if (atexit(disable_raw_mode) != 0) {
        program_exit("atexit");
    }
}

int editor_read_key(void) {
    char c = '\0';
    int nread = 0;

    while ((nread = read(STDIN_FILENO, &c, 1)) != 1) {
        if (nread == -1 && errno != EAGAIN) {
            program_exit("read");
        }
    }

    return c;
}

int get_cursor_position(int* rows, int* cols) {
    char buf[32] = {0};
    unsigned int position = 0;
    unsigned int buf_size = sizeof(buf);

    if (write(STDOUT_FILENO, "\x1b[6n", 4) != 4) {
        return -1;
    }

    while (position < buf_size - 1) {
        if (read(STDIN_FILENO, &buf[position], 1) != 1) {
            break;
        }

        if (buf[position] == 'R') {
            break;
        }

        position++;
    }

    buf[position] = '\0';

    if (buf[0] != '\x1b' || buf[1] != '[') {
        return -1;
    }

    if (sscanf(&buf[2], "%d;%d", rows, cols) != 2) {
        return -1;
    }

    return EXIT_SUCCESS;
}

int get_terminal_size(int* rows, int* cols) {
    struct winsize ws;

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
        if (write(STDOUT_FILENO, "\x1b[999C\x1b[999B", 12) != 12) {
            return -1;
        }

        return get_cursor_position(rows, cols);
    } else {
        *rows = ws.ws_row;
        *cols = ws.ws_col;
    }

    return EXIT_SUCCESS;
}

int is_separator(int c) {
    return isspace((unsigned char)c) || (unsigned char)c == '\0' ||
        strchr(",.()+-/*=~%<>[];", (unsigned char)c) != NULL;
}

void editor_update_syntax(struct editor_row* row) {
    unsigned char* hl = realloc(row->hl, row->rsize + 1);

    if (hl == NULL) {
        program_exit("realloc");
    }

    row->hl = hl;
    memset(row->hl, HL_NORMAL, row->rsize);

    if (e_config.syntax == NULL) {
        return;
    }

    char** keywords = e_config.syntax->keywords;

    char* scs = e_config.syntax->singleline_comment_start;
    char* mcs = e_config.syntax->multiline_comment_start;
    char* mce = e_config.syntax->multiline_comment_end;

    int scs_len = scs ? strlen(scs) : 0;
    int mcs_len = mcs ? strlen(mcs) : 0;
    int mce_len = mce ? strlen(mce) : 0;

    int prev_separator = 1;
    int in_str = 0;
    int in_comment =
        (row->idx > 0 && (e_config.e_rows + row->idx - 1)->hl_open_comment);

    int i = 0;

    while (i < row->rsize) {
        char c = *(row->render + i);
        unsigned char prev_hl = (i > 0) ? *(row->hl + i - 1) : HL_NORMAL;

        if (scs_len && !in_str && !in_comment) {
            if (!strncmp(scs, row->render + i, scs_len)) {
                memset(row->hl + i, HL_COMMENT, row->rsize - i);
                break;
            }
        }

        if (mcs_len && mce_len && !in_str) {
            if (in_comment) {
                *(row->hl + i) = HL_ML_COMMENT;

                if (!strncmp(row->render + i, mce, mce_len)) {
                    memset(row->hl + i, HL_ML_COMMENT, mce_len);

                    i += mce_len;
                    in_comment = 0;
                    prev_separator = 1;
                } else {
                    i++;
                }
                continue;
            } else if (!strncmp(row->render + i, mcs, mcs_len)) {
                memset(row->hl + i, HL_ML_COMMENT, mcs_len);

                i += mcs_len;
                in_comment = 1;
                continue;
            }
        }

        if (e_config.syntax->flags & HL_HIGHLIGHT_STRINGS) {
            if (in_str) {
                *(row->hl + i) = HL_STRING;

                if (c == '\\' && i + 1 < row->rsize) {
                    *(row->hl + i + 1) = HL_STRING;
                    i += 2;

                    continue;
                }

                if (c == in_str) {
                    in_str = 0;
                    prev_separator = 1;
                }

                i++;
                continue;
            }

            if (c == '"' || c == '\'') {
                in_str = c;
                *(row->hl + i) = HL_STRING;
                i++;

                continue;
            }
        }

        if (e_config.syntax->flags & HL_HIGHLIGHT_NUMBERS) {
            if ((isdigit((unsigned char)c) &&
                        (prev_separator || prev_hl == HL_NUMBER)) ||
                    (c == '.' && prev_hl == HL_NUMBER)) {
                *(row->hl + i) = HL_NUMBER;
                i++;
                prev_separator = 0;
                continue;
            }
        }

        if (prev_separator) {
            int j = 0;
            for (j = 0; *(keywords + j); ++j) {
                int klen = strlen(*(keywords + j));
                int kw2 = *(*(keywords + j) + klen - 1) == '|';

                if (kw2) {
                    klen--;
                }

                if (!strncmp(row->render + i, *(keywords + j), klen) &&
                        is_separator(*(row->render + i + klen))) {
                    memset(row->hl + i, kw2 ? HL_KW2 : HL_KW1, klen);
                    i += klen;
                    break;
                }
            }

            if (*(keywords + j) != NULL) {
                prev_separator = 0;
                continue;
            }
        }

        prev_separator = is_separator(c);
        i++;
    }

    int changed = (row->hl_open_comment != in_comment);
    row->hl_open_comment = in_comment;

    if (changed && row->idx + 1 < e_config.num_rows) {
        editor_update_syntax(e_config.e_rows + row->idx + 1);
    }
}

int editor_syntax_to_color(int hl) {
    switch (hl) {
        case HL_COMMENT:
        case HL_ML_COMMENT:
            return 36;
        case HL_KW1:
            return 33;
        case HL_KW2:
            return 32;
        case HL_STRING:
            return 35;
        case HL_NUMBER:
            return 31;
        case HL_MATCH:
            return 34;
        default:
            return 37;
    }
}

void editor_select_syntax_hl() {
    e_config.syntax = NULL;
    if (e_config.file_name == NULL) {
        return;
    }

    char* ext = strrchr(e_config.file_name, '.');

    for (unsigned int i = 0; i < HLDB_ENTRIES; ++i) {
        struct editor_syntax* s = HLDB + i;
        unsigned int j = 0;

        while (*(s->filematch + j)) {
            int is_ext = (**(s->filematch + j) == '.');
            int matches_ext = is_ext && ext && !strcmp(ext, *(s->filematch + j));
            int matches_filename =
                !is_ext && strstr(e_config.file_name, *(s->filematch + j));

            if (matches_ext || matches_filename) {
                e_config.syntax = s;

                for (int filerow = 0; filerow < e_config.num_rows; ++filerow) {
                    editor_update_syntax(e_config.e_rows + filerow);
                }
                return;
            }

            j++;
        }
    }
}

int editor_cx_to_rx(struct editor_row* row, int cx) {
    int rx = 0;

    for (int i = 0; i < cx; ++i) {
        if (*(row->chars + i) == '\t') {
            rx += (TAB_STOP - 1) - (rx % TAB_STOP);
        }

        rx++;
    }

    return rx;
}

void editor_update_row(struct editor_row* row) {
    int num_tabs = 0;

    for (int i = 0; i < row->size; ++i) {
        if (*(row->chars + i) == '\t') {
            num_tabs++;
        }
    }

    free(row->render);

    row->render = malloc(row->size + num_tabs * (TAB_STOP - 1) + 1);
    if (row->render == NULL) {
        program_exit("malloc");
    }

    int idx = 0;

    for (int i = 0; i < row->size; ++i) {
        char curr_char = *(row->chars + i);

        if (curr_char == '\t') {
            *(row->render + idx) = ' ';
            idx++;
            while (idx % TAB_STOP != 0) {
                *(row->render + idx) = ' ';
                idx++;
            }
        } else {
            *(row->render + idx) = curr_char;
            idx++;
        }
    }

    row->render[idx] = '\0';
    row->rsize = idx;

    editor_update_syntax(row);
}

void editor_ins_row(int idx, const char* s, size_t len) {
    if (idx < 0 || idx > e_config.num_rows) {
        return;
    }

    struct editor_row* new_row = realloc(
            e_config.e_rows, sizeof(*e_config.e_rows) * (e_config.num_rows + 1));

    if (new_row == NULL) {
        program_exit("realloc");
    }

    e_config.e_rows = new_row;
    memmove(e_config.e_rows + idx + 1, e_config.e_rows + idx,
            sizeof(*e_config.e_rows) * (e_config.num_rows - idx));

    for (int i = idx + 1; i <= e_config.num_rows; ++i) {
        (e_config.e_rows + i)->idx++;
    }

    struct editor_row* current_row = e_config.e_rows + idx;

    current_row->idx = idx;
    current_row->size = len;
    current_row->chars = malloc(len + 1);

    if (current_row->chars == NULL) {
        program_exit("malloc");
    }

    memcpy(current_row->chars, s, len);
    *(current_row->chars + len) = '\0';

    current_row->rsize = 0;
    current_row->render = NULL;
    current_row->hl = NULL;
    current_row->hl_open_comment = 0;
    e_config.num_rows++;

    editor_update_row(current_row);

    e_config.dirty++;
}

void editor_free_row(struct editor_row* row) {
    free(row->render);
    free(row->chars);
    free(row->hl);
}

void editor_del_row(int idx) {
    if (idx < 0 || idx >= e_config.num_rows) {
        return;
    }

    struct editor_row* current_row = e_config.e_rows + idx;

    editor_free_row(current_row);
    memmove(current_row, current_row + 1,
            sizeof(struct editor_row) * (e_config.num_rows - idx - 1));

    for (int i = idx; i < e_config.num_rows - 1; ++i) {
        (e_config.e_rows + i)->idx--;
    }

    e_config.num_rows--;
    e_config.dirty++;

    if (idx < e_config.num_rows) {
        editor_update_syntax(e_config.e_rows + idx);
    }
}

void editor_row_ins_char(struct editor_row* row, int idx, int c) {
    if (idx < 0 || idx > row->size) {
        idx = row->size;
    }

    char* new_chars = realloc(row->chars, row->size + 2);

    if (new_chars == NULL) {
        program_exit("realloc");
    }

    row->chars = new_chars;

    memmove(row->chars + idx + 1, row->chars + idx, row->size - idx + 1);
    row->size++;
    *(row->chars + idx) = c;
    editor_update_row(row);
    e_config.cursor_x++;
    e_config.dirty++;
}

void editor_ins_nl() {
    if (e_config.cursor_x == 0) {
        editor_ins_row(e_config.cursor_y, "", 0);
    } else {
        struct editor_row* row = e_config.e_rows + e_config.cursor_y;

        editor_ins_row(e_config.cursor_y + 1, row->chars + e_config.cursor_x,
                row->size - e_config.cursor_x);

        row = e_config.e_rows + e_config.cursor_y;
        row->size = e_config.cursor_x;
        *(row->chars + row->size) = '\0';
        editor_update_row(row);
    }

    e_config.cursor_y++;
    e_config.cursor_x = 0;
}

void editor_row_append_str(struct editor_row* row, char* s, size_t len) {
    char* new_chars = realloc(row->chars, row->size + len + 1);

    if (new_chars == NULL) {
        program_exit("realloc");
    }

    row->chars = new_chars;

    memcpy(row->chars + row->size, s, len);
    row->size += len;
    *(row->chars + row->size) = '\0';

    editor_update_row(row);
    e_config.dirty++;
}

void editor_row_del_char(struct editor_row* row, int idx) {
    if (idx < 0 || idx >= row->size) {
        return;
    }

    memmove(row->chars + idx, row->chars + idx + 1, row->size - idx);
    row->size--;
    editor_update_row(row);
    e_config.dirty++;
}

void editor_ins_char(int c) {
    if (e_config.cursor_y == e_config.num_rows) {
        editor_ins_row(e_config.num_rows, "", 0);
    }

    editor_row_ins_char(e_config.e_rows + e_config.cursor_y, e_config.cursor_x,
            c);
}

void editor_del_char() {
    if (e_config.cursor_x == 0 && e_config.cursor_y == 0) {
        return;
    }
    if (e_config.cursor_y == e_config.num_rows) {
        return;
    }

    struct editor_row* row = e_config.e_rows + e_config.cursor_y;

    if (e_config.cursor_x > 0) {
        editor_row_del_char(row, e_config.cursor_x - 1);
        e_config.cursor_x--;
    } else {
        if (e_config.cursor_y == 0) {
            return;
        }

        e_config.cursor_x = (e_config.e_rows + e_config.cursor_y - 1)->size;
        editor_row_append_str(e_config.e_rows + e_config.cursor_y - 1, row->chars,
                row->size);
        editor_del_row(e_config.cursor_y);
        e_config.cursor_y--;
    }
}

char* editor_rows_to_str(int* buf_sz) {
    int len = 0;

    for (int i = 0; i < e_config.num_rows; ++i) {
        struct editor_row* current_row = e_config.e_rows + i;

        len += current_row->size + 1;
    }

    *buf_sz = len;

    char* buf = malloc(len > 0 ? len : 1);
    if (buf == NULL) {
        program_exit("malloc");
    }

    char* p = buf;

    for (int i = 0; i < e_config.num_rows; ++i) {
        struct editor_row* current_row = e_config.e_rows + i;

        memcpy(p, current_row->chars, current_row->size);
        p += current_row->size;
        *p = '\n';
        p++;
    }

    return buf;
}

void editor_open(char* file_name) {
    char* str_dup = strdup(file_name);

    if (str_dup == NULL) {
        program_exit("strdup");
    }

    free(e_config.file_name);
    e_config.file_name = str_dup;
    editor_select_syntax_hl();

    FILE* fp = fopen(e_config.file_name, "r");

    if (fp == NULL) {
        program_exit("fopen");
    }

    char* text = NULL;
    size_t size = 0;
    ssize_t line_len = 0;

    while ((line_len = getline(&text, &size, fp)) != -1) {
        while (line_len > 0 &&
                (text[line_len - 1] == '\r' || text[line_len - 1] == '\n')) {
            line_len--;
        }

        editor_ins_row(e_config.num_rows, text, line_len);
    }

    free(text);
    fclose(fp);
    e_config.dirty = 0;
}

void editor_save() {
    if (e_config.file_name == NULL) {
        return;
    }

    int len = 0;
    char* buf = editor_rows_to_str(&len);

    int fd = open(e_config.file_name, O_RDWR | O_CREAT, 0644);

    if (fd != -1) {
        if (ftruncate(fd, len) != -1) {
            if (write(fd, buf, len) == len) {
                close(fd);
                free(buf);
                e_config.dirty = 0;
                return;
            }
        }

        close(fd);
    }

    free(buf);
}

void editor_free(void) {
    for (int i = 0; i < e_config.num_rows; ++i) {
        editor_free_row(e_config.e_rows + i);
    }

    free(e_config.e_rows);
    free(e_config.file_name);
}

struct abuf {
    char* buf;
    int len;
};

void ab_append(struct abuf* ab, const char* s, int len) {
    char* new_buf = realloc(ab->buf, ab->len + len);

    if (new_buf == NULL) {
        program_exit("realloc");
    }

    memcpy(&new_buf[ab->len], s, len);

    ab->buf = new_buf;
    ab->len += len;
}

void ab_free(struct abuf* ab) { free(ab->buf); }

void editor_scroll() {
    e_config.render_x = 0;

    if (e_config.cursor_y < e_config.num_rows) {
        e_config.render_x =
            editor_cx_to_rx(e_config.e_rows + e_config.cursor_y, e_config.cursor_x);
    }

    if (e_config.cursor_y < e_config.row_off) {
        e_config.row_off = e_config.cursor_y;
    }
    if (e_config.cursor_y >= e_config.row_off + e_config.screen_rows) {
        e_config.row_off = e_config.cursor_y - e_config.screen_rows + 1;
    }

    if (e_config.render_x < e_config.col_off) {
        e_config.col_off = e_config.render_x;
    }
    if (e_config.render_x >= e_config.col_off + e_config.screen_cols) {
        e_config.col_off = e_config.render_x - e_config.screen_cols + 1;
    }
}

void editor_draw_rows(struct abuf* ab) {
    for (int y = 0; y < e_config.screen_rows; ++y) {
        int file_row = y + e_config.row_off;

        if (file_row >= e_config.num_rows) {
            ab_append(ab, "~", 1);
        } else {
            int len = (e_config.e_rows + file_row)->rsize - e_config.col_off;

            if (len < 0) {
                len = 0;
            }
            if (len > e_config.screen_cols) {
                len = e_config.screen_cols;
            }

            if (len > 0) {
                struct editor_row* current_row = e_config.e_rows + file_row;
                char* c = current_row->render + e_config.col_off;
                unsigned char* hl = current_row->hl + e_config.col_off;
                int current_color = -1;

                for (int i = 0; i < len; ++i) {
                    if (iscntrl((unsigned char)*(c + i))) {
                        char sym = *(c + i) <= 26 ? '@' + *(c + i) : '?';

                        ab_append(ab, "\x1b[7m", 4);
                        ab_append(ab, &sym, 1);
                        ab_append(ab, "\x1b[m", 3);

                        if (current_color != -1) {
                            char buf[16] = {0};
                            int char_len =
                                snprintf(buf, sizeof(buf), "\x1b[%dm", current_color);
                            ab_append(ab, buf, char_len);
                        }
                    } else if (*(hl + i) == HL_NORMAL) {
                        if (current_color != -1) {
                            ab_append(ab, "\x1b[39m", 5);
                            current_color = -1;
                        }

                        ab_append(ab, c + i, 1);
                    } else {
                        int color = editor_syntax_to_color(*(hl + i));

                        if (color != current_color) {
                            current_color = color;
                            char buf[16] = {0};
                            int char_len = snprintf(buf, sizeof(buf), "\x1b[%dm", color);

                            ab_append(ab, buf, char_len);
                        }

                        ab_append(ab, c + i, 1);
                    }
                }

                ab_append(ab, "\x1b[39m", 5);
            }
        }

        ab_append(ab, "\x1b[K", 3);

        if (y < e_config.screen_rows - 1) {
            ab_append(ab, CRLF, 2);
        }
    }
}

void editor_move_cursor(char key) {
    struct editor_row* row = e_config.cursor_y >= e_config.num_rows
        ? NULL
        : e_config.e_rows + e_config.cursor_y;

    switch (key) {
        case 'H':
            if (e_config.cursor_x != 0) {
                e_config.cursor_x--;
            } else if (e_config.cursor_y > 0) {
                e_config.cursor_y--;
                e_config.cursor_x = (e_config.e_rows + e_config.cursor_y)->size;
            }
            break;
        case 'J':
            if (e_config.cursor_y < e_config.num_rows) {
                e_config.cursor_y++;
            }
            break;
        case 'K':
            if (e_config.cursor_y != 0) {
                e_config.cursor_y--;
            }
            break;
        case 'L':
            if (row && e_config.cursor_x < row->size) {
                e_config.cursor_x++;
            } else if (row && e_config.cursor_x == row->size) {
                e_config.cursor_y++;
                e_config.cursor_x = 0;
            }
            break;
    }

    row = e_config.cursor_y >= e_config.num_rows
        ? NULL
        : e_config.e_rows + e_config.cursor_y;

    int row_len = row ? row->size : 0;

    if (e_config.cursor_x > row_len) {
        e_config.cursor_x = row_len;
    }
}

void editor_process_keypress(void) {
    static int quit_times = QUIT_TIMES;
    int c = editor_read_key();

    switch (c) {
        case '\r':
            editor_ins_nl();
            break;
        case CTRL_KEY('q'):
            if (e_config.dirty && quit_times > 0) {
                quit_times--;
                return;
            }

            write(STDOUT_FILENO, "\x1b[2J", 4);
            write(STDOUT_FILENO, "\x1b[H", 3);
            exit(0);
            break;
        case CTRL_KEY('s'):
            editor_save();
            break;
        case 127:
        case CTRL_KEY('h'):
            editor_del_char();
            break;
        case 'H':
        case 'J':
        case 'K':
        case 'L':
            editor_move_cursor(c);
            break;
        case CTRL_KEY('l'):
        case '\x1b':
            break;
        default:
            editor_ins_char(c);
            break;
    }

    quit_times = QUIT_TIMES;
}

void editor_refresh_screen(void) {
    editor_scroll();

    struct abuf ab = {NULL, 0};

    ab_append(&ab, "\x1b[?25l", 6);
    ab_append(&ab, "\x1b[H", 3);

    editor_draw_rows(&ab);

    char buf[32] = {0};
    snprintf(buf, sizeof(buf), "\x1b[%d;%dH",
            (e_config.cursor_y - e_config.row_off) + 1,
            (e_config.render_x - e_config.col_off) + 1);

    ab_append(&ab, buf, strlen(buf));
    ab_append(&ab, "\x1b[?25h", 6);

    write(STDOUT_FILENO, ab.buf, ab.len);
    ab_free(&ab);
}

void init_editor(void) {
    e_config.file_name = NULL;

    e_config.cursor_x = 0;
    e_config.cursor_y = 0;
    e_config.render_x = 0;

    e_config.row_off = 0;
    e_config.col_off = 0;

    e_config.num_rows = 0;
    e_config.dirty = 0;

    e_config.e_rows = NULL;

    e_config.syntax = NULL;

    if (get_terminal_size(&e_config.screen_rows, &e_config.screen_cols) == -1) {
        program_exit("get_terminal_size");
    }
}

int main(int argc, char** argv) {
    enable_raw_mode();
    init_editor();

    if (atexit(editor_free) != 0) {
        program_exit("atexit");
    }

    if (argc > 1) {
        editor_open(argv[1]);
    }

    for (;;) {
        editor_refresh_screen();
        editor_process_keypress();
    }

    return EXIT_SUCCESS;
}
