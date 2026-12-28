// The user program: runs in user mode and asks the kernel for everything via syscalls.
#include "os.h"

// ---------------------------------------------------------------------------
// Startup and system calls
// ---------------------------------------------------------------------------

// First code to run (see user.ld): sets up the stack and calls main.
__attribute__((section(".text.start"), naked))
void start(void) {
    __asm__ __volatile__(
        "la sp, __stack_top\n"
        "call main\n");
}

// ecall hands control to the kernel: a3 = number, a0..a2 = arguments.
// The result comes back in a0.
static int syscall(int number, int arg0, int arg1, int arg2) {
    register int a0 __asm__("a0") = arg0;
    register int a1 __asm__("a1") = arg1;
    register int a2 __asm__("a2") = arg2;
    register int a3 __asm__("a3") = number;
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a3) : "memory");
    return a0;
}

void putchar(char ch) { syscall(SYS_PUTCHAR, ch, 0, 0); }
static int getchar(void) { return syscall(SYS_GETCHAR, 0, 0, 0); }
static void exit(void) { syscall(SYS_EXIT, 0, 0, 0); }
static void shutdown(void) { syscall(SYS_SHUTDOWN, 0, 0, 0); }
static void info(void) { syscall(SYS_INFO, 0, 0, 0); }
static int touch(const char *name) { return syscall(SYS_TOUCH, (int)name, 0, 0); }
static int rm(const char *name) { return syscall(SYS_REMOVE, (int)name, 0, 0); }
static int listfile(int i, char *name) { return syscall(SYS_LIST, i, (int)name, 0); }

static int readfile(const char *name, char *buf, int len) {
    return syscall(SYS_READFILE, (int)name, (int)buf, len);
}

static int writefile(const char *name, const char *buf, int len) {
    return syscall(SYS_WRITEFILE, (int)name, (int)buf, len);
}

// ---------------------------------------------------------------------------
// Reading a line from the keyboard
// ---------------------------------------------------------------------------

#define LINE_MAX 128

// Reads up to Enter. Returns -1 if the line is too long.
static int read_line(char *line) {
    int len = 0;
    for (;;) {
        int ch = getchar();
        if (ch == 0x1b) {                       // arrow keys: ESC [ x, ignored
            if (getchar() == '[')
                getchar();
        } else if (ch == '\b' || ch == 0x7f) {  // backspace
            if (len > 0) {
                len--;
                printf("\b \b");
            }
        } else if (ch == '\r') {                // Enter
            putchar('\n');
            line[len] = '\0';
            return len;
        } else if (len == LINE_MAX - 1) {
            line[len] = '\0';
            return -1;
        } else {
            putchar(ch);
            line[len++] = ch;
        }
    }
}

static char *skip_spaces(char *s) {
    while (*s == ' ')
        s++;
    return s;
}

// ---------------------------------------------------------------------------
// ed: line editor
// ---------------------------------------------------------------------------

static char text[FILE_DATA_MAX];    // content of the open file
static int text_len;

static int count_lines(void) {
    int n = 0;
    for (int i = 0; i < text_len; i++)
        if (text[i] == '\n' || i == text_len - 1)
            n++;
    return n;
}

// Offset where line n starts (the first one is 0).
static int line_start(int n) {
    int i = 0;
    while (i < text_len && n > 0)
        if (text[i++] == '\n')
            n--;
    return i;
}

// Replaces text[start..end) with a new line; line == NULL just deletes.
// Inserting, editing and deleting are all cases of this operation.
static bool replace(int start, int end, const char *line) {
    int len = line ? strlen(line) + 1 : 0;      // +1 for the '\n'
    if (text_len - (end - start) + len > FILE_DATA_MAX)
        return false;

    memmove(text + start + len, text + end, text_len - end);
    if (line) {
        memcpy(text + start, line, len - 1);
        text[start + len - 1] = '\n';
    }
    text_len += len - (end - start);
    return true;
}

static void print_lines(void) {
    if (text_len == 0) {
        printf("(empty)\n");
        return;
    }
    for (int n = 0; n < count_lines(); n++) {
        printf("%d\t", n + 1);
        for (int i = line_start(n); i < text_len && text[i] != '\n'; i++)
            putchar(text[i]);
        putchar('\n');
    }
}

static bool save(const char *name) {
    if (writefile(name, text, text_len) < 0) {
        printf("?\n");
        return false;
    }
    printf("%d bytes\n", text_len);
    return true;
}

static void cmd_ed(const char *name) {
    text_len = readfile(name, text, FILE_DATA_MAX);
    if (text_len < 0) {
        printf("%s: not found\n", name);
        return;
    }

    bool modified = false;
    for (;;) {
        printf(": ");
        char line[LINE_MAX];
        if (read_line(line) < 0) {
            printf("?\n");
            continue;
        }

        // A command is: a letter, an optional line number, optional text.
        char *p = skip_spaces(line);
        char cmd = *p;
        if (cmd == '\0')
            continue;
        p++;

        bool quit = cmd == 'w' && *p == 'q';    // wq
        bool force = cmd == 'q' && *p == '!';   // q!
        if (quit || force)
            p++;
        if (*p != '\0' && *p != ' ') {
            printf("?\n");
            continue;
        }

        int n = 0;
        for (p = skip_spaces(p); *p >= '0' && *p <= '9'; p++)
            n = n * 10 + (*p - '0');
        p = skip_spaces(p);

        bool ok = true;
        if (cmd == 'p') {
            print_lines();
        } else if (cmd == 'a') {                // append after line n
            ok = n <= count_lines() && replace(line_start(n), line_start(n), p);
            modified |= ok;
        } else if (cmd == 'e' || cmd == 'd') {  // edit or delete line n
            ok = n >= 1 && n <= count_lines() &&
                 replace(line_start(n - 1), line_start(n), cmd == 'e' ? p : NULL);
            modified |= ok;
        } else if (cmd == 'w') {
            if (save(name)) {
                if (quit)
                    return;
                modified = false;
            }
        } else if (cmd == 'q') {
            if (!modified || force)
                return;
            printf("unsaved changes (w to save, q! to discard)\n");
        } else {
            printf("commands: p  d N  e N <text>  a N <text>  w  q  q!\n");
        }

        if (!ok)
            printf("?\n");
    }
}

// ---------------------------------------------------------------------------
// Shell commands
// ---------------------------------------------------------------------------

static void cmd_ls(void) {
    char name[FILE_NAME_MAX];
    for (int i = 0; i < FILES_MAX; i++)
        if (listfile(i, name) > 0)
            printf("%s\n", name);
}

static void cmd_cat(const char *name) {
    char buf[FILE_DATA_MAX];
    int len = readfile(name, buf, sizeof(buf));
    if (len < 0)
        printf("%s: not found\n", name);
    for (int i = 0; i < len; i++)
        putchar(buf[i]);
}

static void cmd_touch(const char *name) {
    if (readfile(name, NULL, 0) >= 0)
        printf("%s: exists\n", name);
    else if (touch(name) < 0)
        printf("%s: failed\n", name);
}

static void cmd_rm(const char *name) {
    if (rm(name) < 0)
        printf("%s: not found\n", name);
}

// Commands that work on a file.
static const struct {
    const char *name;
    void (*run)(const char *file);
} file_commands[] = {
    {"touch", cmd_touch},
    {"rm", cmd_rm},
    {"cat", cmd_cat},
    {"ed", cmd_ed},
};

static void run_command(const char *cmd, const char *arg) {
    for (size_t i = 0; i < sizeof(file_commands) / sizeof(file_commands[0]); i++) {
        if (!strcmp(cmd, file_commands[i].name)) {
            if (*arg)
                file_commands[i].run(arg);
            else
                printf("usage: %s <name>\n", cmd);
            return;
        }
    }

    if (!strcmp(cmd, "ls"))
        cmd_ls();
    else if (!strcmp(cmd, "clear"))
        printf("\x1b[2J\x1b[H");               // ANSI escape sequence
    else if (!strcmp(cmd, "info"))
        info();
    else if (!strcmp(cmd, "exit"))
        exit();
    else if (!strcmp(cmd, "shutdown"))
        shutdown();
    else
        printf("%s: unknown command\n", cmd);
}

void main(void) {
    for (;;) {
        for (int i = 0; i < LINE_WIDTH - 2; i++)
            putchar('-');
        printf("\n> ");

        char line[LINE_MAX];
        if (read_line(line) < 0) {
            printf("command line too long\n");
            continue;
        }

        // Splits the line into command and argument, trimming spaces.
        char *cmd = skip_spaces(line);
        char *arg = cmd;
        while (*arg && *arg != ' ')
            arg++;
        if (*arg)
            *arg++ = '\0';
        arg = skip_spaces(arg);
        for (int i = strlen(arg); i > 0 && arg[i - 1] == ' '; i--)
            arg[i - 1] = '\0';

        if (*cmd)
            run_command(cmd, arg);
    }
}
