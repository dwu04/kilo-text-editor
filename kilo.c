#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define CRLF "\r\n"
#define CTRL_KEY(key) ((key) & 0x1f)

struct editor_row {
    int size;
    char *chars;
};

struct editor_e_config {
    int cursor_x;
    int cursor_y;
    int screen_rows;
    int screen_cols;
    int num_rows;

    struct termios original_termios_p;
    struct editor_row *e_rows;
} e_config;

void program_exit(const char *function_name) {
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

char editor_read_key(void) {
    char c = '\0';
    int nread = 0;

    while ((nread = read(STDIN_FILENO, &c, 1)) != 1) {
        if (nread == -1 && errno == EAGAIN) {
            program_exit("read");
        }
    }

    return c;
}

int get_cursor_position(int *rows, int *cols) {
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

int get_terminal_size(int *rows, int *cols) {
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

void editor_append_rows(const char *s, size_t len) {
    struct editor_row *new_row = realloc(
            e_config.e_rows,
            sizeof(*e_config.e_rows) * (e_config.num_rows + 1));

    if (new_row == NULL) {
        program_exit("realloc");
    }

    e_config.e_rows = new_row;

    int at = e_config.num_rows;
    struct editor_row *current_row = e_config.e_rows + at;

    current_row->size = len;
    current_row->chars = malloc(len + 1);

    if (current_row->chars == NULL) {
        program_exit("malloc");
    }

    memcpy(current_row->chars, s, len);
    *(current_row->chars + len) = '\0';
    e_config.num_rows++;
}

void editor_open(char *file_name) {
    FILE *fp = fopen(file_name, "r");

    if (fp == NULL) {
        program_exit("fopen");
    }

    char *text = NULL;
    size_t size = 0;
    ssize_t line_len = 0;

    while ((line_len = getline(&text, &size, fp)) != -1) {
        while (line_len > 0 &&
                (text[line_len - 1] == '\r' || text[line_len - 1] == '\n')) {
            line_len--;
        }

        editor_append_rows(text, line_len);
    }

    free(text);
    fclose(fp);
}

void editor_free(void) {
    for (int i = 0; i < e_config.num_rows; ++i) {
        free((e_config.e_rows + i)->chars);
    }

    free(e_config.e_rows);
}

struct abuf {
    char *buf;
    int len;
};

void ab_append(struct abuf *ab, const char *s, int len) {
    char *new_buf = realloc(ab->buf, ab->len + len);

    if (new_buf == NULL) {
        program_exit("realloc");
    }

    memcpy(&new_buf[ab->len], s, len);

    ab->buf = new_buf;
    ab->len += len;
}

void ab_free(struct abuf *ab) {
    free(ab->buf);
}

void editor_draw_rows(struct abuf *ab) {
    for (int y = 0; y < e_config.screen_rows; ++y) {
        if (y >= e_config.num_rows) {
            ab_append(ab, "~", 1);
        } else {
            int len = (e_config.e_rows + y)->size;

            if (len > e_config.screen_cols) {
                len = e_config.screen_cols;
            }

            ab_append(ab, (e_config.e_rows + y)->chars, len);
        }

        ab_append(ab, "\x1b[K", 3);

        if (y < e_config.screen_rows - 1) {
            ab_append(ab, CRLF, 2);
        }
    }
}

void editor_move_cursor(char key) {
    switch (key) {
        case 'h':
            if (e_config.cursor_x != 0) {
                e_config.cursor_x--;
            }
            break;
        case 'j':
            if (e_config.cursor_y != e_config.screen_rows - 1) {
                e_config.cursor_y++;
            }
            break;
        case 'k':
            if (e_config.cursor_y != 0) {
                e_config.cursor_y--;
            }
            break;
        case 'l':
            if (e_config.cursor_x != e_config.screen_cols - 1) {
                e_config.cursor_x++;
            }
            break;
    }
}

void editor_process_keypress(void) {
    char c = editor_read_key();

    switch (c) {
        case CTRL_KEY('q'):
            write(STDOUT_FILENO, "\x1b[2J", 4);
            write(STDOUT_FILENO, "\x1b[H", 3);
            exit(0);
            break;
        case 'h':
        case 'j':
        case 'k':
        case 'l':
            editor_move_cursor(c);
            break;
    }
}

void editor_refresh_screen(void) {
    struct abuf ab = {NULL, 0};

    ab_append(&ab, "\x1b[?25l", 6);
    ab_append(&ab, "\x1b[H", 3);

    editor_draw_rows(&ab);

    char buf[32] = {0};
    snprintf(buf, sizeof(buf), "\x1b[%d;%dH",
            e_config.cursor_y + 1, e_config.cursor_x + 1);

    ab_append(&ab, buf, strlen(buf));
    ab_append(&ab, "\x1b[?25h", 6);

    write(STDOUT_FILENO, ab.buf, ab.len);
    ab_free(&ab);
}

void init_editor(void) {
    e_config.cursor_x = 0;
    e_config.cursor_y = 0;
    e_config.num_rows = 0;
    e_config.e_rows = NULL;

    if (get_terminal_size(&e_config.screen_rows, &e_config.screen_cols) == -1) {
        program_exit("get_terminal_size");
    }
}

int main(int argc, char **argv) {
    enable_raw_mode();
    init_editor();

    if (argc > 1) {
        editor_open(argv[1]);
    }

    for (;;) {
        editor_refresh_screen();
        editor_process_keypress();
    }

    return EXIT_SUCCESS;
}

