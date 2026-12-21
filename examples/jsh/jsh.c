/* jsh.c - Jon's Shell */
/* Copyright (c) 2026 Jon Mayo - MIT-0 OR Public Domain */
/* Introduction
 * ============
 *
 * A subset of the POSIX shell for tiny systems. Beyond the V7 Bourne shell it
 * adds functions with local variables, $(( )) arithmetic and the $( ) command
 * substitution syntax (no V7 backticks); it keeps the V7 control structures,
 * && / || lists, until, pipelines and here-documents, and omits command-line
 * globbing, [[ ]], arrays and job control.
 * Implemented as a hand-written recursive descent parser.
 *
 * Grammar
 * -------
 *
 * program      = list? EOF
 * list         = simple_list (';' simple_list)* ';'?
 * list = simple_list ( terminator simple_list )* terminator?
 * terminator = ';' | '\n'
 * simple_list  = pipeline ( ('&&' | '||') pipeline )*
 * pipeline     = command ( '|' command )*
 * command      = simple_cmd | compound_cmd | funcdef
 * simple_cmd   = (assignment)* (word)* (redir)*
 * compound_cmd = if_cmd | while_cmd | for_cmd | case_cmd
 *              | '{' list '}' | '(' list ')'
 *
 * if_cmd       = 'if' list 'then' list
 *                ('elif' list 'then' list )*
 *                ('else' list )? 'fi'
 * while_cmd    = 'while' list 'do' list 'done'
 * for_cmd      = 'for' NAME ('in' word*)? ';' 'do' list 'done'
 * case_cmd     = 'case' word 'in' (pattern ')' list ';;')* 'esac'
 *
 * funcdef      = NAME '(' ')' '{' list '}'
 * assignment   = NAME '=' word
 * redir        = ('<' | '>' | '>>' | '<<') word
 *              | NUMBER ('<' | '>' | '>>') word
 * word         = (CHAR | '$' NAME | '${' NAME '}' | '$(' list ')'
 *              | '\'' ... '\'' | '"' ... '"' | '\\' CHAR)+
 * pattern      = word ('|' word)*
 *
 * Tokens
 * ------
 *
 * Two-character tokens emitted by the lexer as single units:
 *   ${  $(  $((  ))  &&  ||  >>  <<  ;;
 * Single-character tokens:
 *   |  ;  <  >  (  )  {  }  \n
 * Everything else is a WORD or NUMBER.
 *
 * Arithmetic - $(( expr ))
 * ------------------------
 *
 * Integer-only expression evaluator using shunting-yard.
 * The shell lexer sees $(( as a single token and scans for the
 * matching )) by tracking paren depth (start at 2, ( increments,
 * ) decrements, done at 0). The inner string is handed to the
 * arithmetic evaluator as an opaque expression. Bare identifiers
 * are implicitly treated as $NAME variable references.
 *
 * Operator precedence (high to low):
 *   unary -
 *   * / %
 *   + -
 *   < <= > >=
 *   == !=
 *   = += -= *= /= %=       (right-associative)
 *
 * Word expansion order
 * --------------------
 *
 * 1. ${var} variable substitution (and $var, $?, $@, $1, etc.)
 * 2. $(cmd) command substitution
 * 3. $((expr)) arithmetic substitution
 * 4. Field splitting (IFS)
 * 5. Pathname expansion (glob)
 *
 * Single quotes suppress all expansion.
 * Double quotes suppress field splitting and globbing but allow $
 * expansions.
 *
 * What we include (over V6 Thompson shell)
 * -----------------------------------------
 *
 * - Variables ($var, $1, $@, $#, $?, $$)
 * - Control flow (if/elif/else/fi, while/do/done, until/do/done,
 *   for/in/do/done, case/esac)
 * - Functions (NAME() { list; })
 * - Built-ins true, false and : for a status without a program
 * - export NAME[=value] to pass a variable to child processes
 * - Comments (# to end of line) in command position
 * - && / || short-circuit lists
 * - Here-documents (<<WORD)
 * - Subshells ( list )
 * - Brace groups { list; }
 * - Command substitution $(cmd)
 * - Arithmetic expansion $((expr))
 *
 * What we skip (vs POSIX sh / bash)
 * ----------------------------------
 *
 * - Backquote `cmd` substitution (use $() instead)
 * - [[ ]] extended test
 * - Arrays
 * - select
 * - Process substitution <(...)
 * - Tilde expansion
 * - Most set/shopt options
 *
 * Internal Design
 * ---------------
 *
 * General principle: parser calls next_token [lexer], lexer calls reader [xgetline].
 *
 * Bugs
 * ----
 *
 * [ ] Syntax errors in function definitions can leak memory.
 * [x] Keywords should only be parsed in command positions. A reserved word past
 *     the command name is now an ordinary argument (echo done prints "done").
 *
 * TODO
 * ----
 *
 * [x] call functions, with positional parameters ($1..$9, $@, $#, $0) swapped
 *     for the call's arguments and a local-variable frame per call
 * [x] variables, both global and local (the `local` built-in declares names in
 *     the current function frame)
 * [ ] remaining built-ins: eval, exec, dot (.), test/[
 *     (break, continue, return, local, export, set, true, false and : are
 *     done; kill is a built-in only where the platform defines PORT_HAVE_KILL,
 *     otherwise it resolves as an external command)
 *
 * References
 * ----------
 *
 * [IEEE Std 1003.1-2017, Shell Command Language](https://pubs.opengroup.org/onlinepubs/9699919799/utilities/V3_chap02.html)
 *
 */

/* The single source of truth for the version. The @version tag marks the line
 * for the Makefile, which pulls the number out with sed; the shell itself
 * prints it for `jsh --version`. */
#define JSH_VERSION "1.0.0"	/* @version */

#include "port.h"

/*****************************************************************************
 * Macros
 ****************************************************************************/

#define ARENA_SIZE 16384
#define MAXVARNAME 32
#define MAXLINE 2048
#define MAXARGS  64
/* No job table (jobs/fg/bg): `cmd &` runs fire-and-forget, reaped at the
 * prompt (POSIX) or at shell exit (the skj-run sandbox, which has no process
 * suspension, so stop/resume job control does not apply). */

/*****************************************************************************
 * Type definitions
 ****************************************************************************/

/* token types */
enum toktype {
    T_EOF = 0,
    T_WORD,     /* unquoted or quoted word */
    T_NEWLINE,  /* \n */
    T_SEMI,     /* ; */
    T_DSEMI,    /* ;; */
    T_PIPE,     /* | */
    T_AND,      /* && */
    T_OR,       /* || */
    T_AMP,      /* & */
    T_LESS,     /* < */
    T_GREAT,    /* > */
    T_DGREAT,   /* >> */
    T_DLESS,    /* << */
    T_LPAREN,   /* ( */
    T_RPAREN,   /* ) */
    T_LBRACE,   /* { */
    T_RBRACE,   /* } */
    T_IF,
    T_ELSE,
    T_THEN,
    T_ELIF,
    T_FI,
    T_FOR,
    T_IN,
    T_WHILE,
    T_UNTIL,
    T_DO,
    T_DONE,
    T_CASE,
    T_ESAC,
    /* ${ $( $(( are handled during word expansion, not as tokens */
};

struct token {
    int type;
    char *str;  /* points into linebuf, null-terminated */
};

/* AST node types */
enum nodetype {
    N_CMD,      /* simple command: argv + redirs */
    N_PIPE,     /* left | right */
    N_LIST,     /* left ; right  or  left && right  or  left || right */
    N_BACK,     /* cmd & */
    N_REDIR,    /* redir wrapping a cmd */
    N_SUBSHELL, /* ( list ) */
    N_IF,       /* if/elif/else/fi */
    N_WHILE,    /* while/do/done */
    N_FOR,      /* for/in/do/done */
    N_CASE,     /* case/in/esac */
    N_ASSIGN,   /* NAME=value (optionally prefixing a command) */
};

struct node;

struct node_cmd {
    int type;       /* N_CMD */
    char **argv;
    int argc;
};

struct node_pipe {
    int type;       /* N_PIPE */
    struct node *left;
    struct node *right;
};

struct node_list {
    int type;       /* N_LIST */
    int op;         /* T_SEMI, T_AND, T_OR */
    struct node *left;
    struct node *right;
};

struct node_back {
    int type;       /* N_BACK */
    struct node *cmd;
};

struct node_redir {
    int type;       /* N_REDIR */
    int rtype;      /* T_LESS, T_GREAT, T_DGREAT, T_DLESS */
    int fd;         /* file descriptor (-1 = default) */
    char *file;
    struct node *cmd;
};

struct node_subshell {
    int type;       /* N_SUBSHELL */
    struct node *body;
};

struct node_if {
    int type;       /* N_IF */
    struct node *cond;
    struct node *then_body;
    struct node *else_body; /* NULL or another N_IF for elif */
};

struct node_while {
    int type;       /* N_WHILE */
    int negate;     /* until loops: run the body while the condition fails */
    struct node *cond;
    struct node *body;
};

struct node_for {
    int type;       /* N_FOR */
    char *var;
    char **words;
    int nwords;
    struct node *body;
};

struct node_assign {
    int type;       /* N_ASSIGN */
    char *var;
    char *value;
    struct node *cmd; /* NULL for bare assignment, else points to a chain of N_ASSIGN to an N_CMD */
};

/* one clause of a case: alternative patterns and the body to run on a match */
struct node_case_item {
    char **patterns;            /* NULL-terminated list of glob patterns */
    struct node *body;
    struct node_case_item *next;
};

struct node_case {
    int type;       /* N_CASE */
    char *word;     /* the word matched against each clause's patterns */
    struct node_case_item *items;
};

struct node {
    union {
        int type;
        struct node_cmd cmd;
        struct node_pipe pipe;
        struct node_list list;
        struct node_back back;
        struct node_redir redir;
        struct node_subshell subshell;
        struct node_if if_;
        struct node_while while_;
        struct node_for for_;
        struct node_assign assign;
        struct node_case case_;
    };
};

enum builtin {
    B_EXIT,
    B_CD,
    B_BREAK,
    B_CONTINUE,
    B_RETURN,
    B_LOCAL,
    B_EXPORT,
#ifdef PORT_HAVE_KILL
    B_KILL,
#endif
    B_SET,
    B_TRUE,
    B_FALSE,
    B_COLON,
};

/* function definition */
struct func {
    char *name;
    struct node *body;
    struct func *next;
};

/* variable definition - immutable strings "var\0value\0" */
struct var {
    struct var *next;
    char data[];
};

struct var_frame {
    // TODO: Question: can we arena-allocate local variables?
    struct var *head;
    struct var_frame *next;
};

/*****************************************************************************
 * Prototypes
 ****************************************************************************/

static jmp_buf j_parser_top;
static void die(const char *res);
static void die_p(const char *res);
static void drain_background(void);
#ifndef PORT_SERIAL
static void announce_bg(port_handle pid);
#endif
static void full_write(int fd, const void *buf, size_t n);
static int xgetline(void);
static void *arena_alloc(int size);
static void arena_reset(void);
static void *node_alloc(int size);
static char *xstrdup(const char *s);
static struct node *p_program(void);
static struct node *p_list(void);
static struct node *p_simple_list(void);
static struct node *p_pipeline(void);
static struct node *p_command(void);
static struct node *p_simple_cmd_or_funcdef(void);
static struct node *p_compound_cmd(void);
static struct node *p_if_cmd(void);
static struct node *p_while_cmd(void);
static struct node *p_for_cmd(void);
static struct node *p_case_cmd(void);
static int next_token(void);
static int peek_token(void);
static void expect(int type, const char *reason);
static struct func *newfunc(const char *name, struct node *body);
static struct func *findfunc(const char *name);
static void freefunc(struct func *func);
static int delfunc(const char *name);
#ifdef PORT_HAVE_FORK
static port_handle spawn(char *argv[], int forked_flag);
#else
static port_handle spawn_stage(struct node *stage, const int base[3]);
#endif
static int execute_tree(struct node *n, int forked_flag);
static struct var_frame var_frame_global, *var_frame_head = &var_frame_global;

/*****************************************************************************
 * Globals
 ****************************************************************************/

#ifdef PORT_HAS_RAW_TTY
static char crlf[3] = "\r\n";	/* the raw reader ends a line with CR LF */
#endif
static const char * const prompt = "$ "; /* TODO: make this run-time configurable */
static const char * const builtin_list[] = {
    [B_EXIT] = "exit", [B_CD] = "cd",
    [B_BREAK] = "break", [B_CONTINUE] = "continue",
    [B_RETURN] = "return", [B_LOCAL] = "local",
    [B_EXPORT] = "export",
#ifdef PORT_HAVE_KILL
    [B_KILL] = "kill",
#endif
    [B_SET] = "set",
    [B_TRUE] = "true", [B_FALSE] = "false", [B_COLON] = ":",
/* Not yet implemented:
 * [B_DOT] = ".",
 * [B_EVAL] = "eval",
 * [B_EXEC] = "exec",
 * [B_TEST] = "test",
 * [B_BRACKET] = "[", // but not bash's "[[" syntax
 */
};
static char linebuf[MAXLINE];
static unsigned linebuf_len;
static int last_line; /* xgetline() has seen an EOF, or user has typed "exit" */
static int terminal_mode; /* true if standard input is an interactive terminal */
static struct token cur_tok;    /* current token */
static struct token peek_tok;   /* look-ahead token */
static int have_peek; /* is peek_tok valid? */
static char *lexpos; /* current position in linebuf for lexer */
static int in_funcdef; /* set/clear when entering/leaving funcdef. this changes the allocation between arena and malloc/calloc. */
static struct func *func_head;
static int last_status; /* holds most recent exit status from execute_tree */
static int silent_command_count; /* 0 = show return status */

/*
 * Set while an N_BACK runs its command, so N_CMD spawns it in the background
 * (no wait) instead of foreground. Only a simple command is backgrounded;
 * compound constructs run in the foreground, since there is no fork to isolate
 * them. The flag is consumed at the leaf so it does not leak into a function
 * body run for the same command.
 */
static int bg_pending;

/*
 * Loop control for break/continue. A builtin sets loop_ctl and loop_ctl_count;
 * the enclosing loop in execute_tree consumes it. A count above 1 breaks or
 * continues that many enclosing loops, so the signal is left set (count
 * decremented) for the outer loop to see. loop_depth guards the builtins so a
 * break or continue outside any loop is reported rather than leaking.
 */
enum { LC_NONE = 0, LC_BREAK = 1, LC_CONTINUE = 2 };
static int loop_ctl;        /* LC_NONE, LC_BREAK, or LC_CONTINUE */
static int loop_ctl_count;  /* number of enclosing loops still to act on */
static int loop_depth;      /* dynamic nesting of for/while loops */

/*
 * return control. func_return is set by the return builtin and unwinds the
 * running function body, skipping the rest of lists and stopping any enclosing
 * loops, until the call in execute_tree consumes it. func_depth guards the
 * builtin so a return outside any function is reported.
 */
static int func_return;         /* set to unwind the current function body */
static int func_return_status;  /* status the function returns with */
static int func_depth;          /* dynamic nesting of function calls */

/*
 * Positional parameters. pos_params[0] is $1, pos_nparams is $#, pos_zero is
 * $0. Set from the shell's own argv at startup and swapped for a function's
 * arguments while its body runs. $@ and $* expand to all of them.
 */
static char **pos_params;
static int pos_nparams;
static char *pos_zero = "jsh";

/*
 * `set` installs new positional parameters into a malloc'd, NULL-terminated
 * array owned by the current scope; pos_params then points at it. A function
 * call saves and clears this, so a `set` inside a function affects only that
 * call and its storage is freed when the call returns.
 */
static char **pos_owned;

static void
free_pos_owned(void)
{
    int i;

    if (pos_owned == NULL)
        return;
    for (i = 0; pos_owned[i] != NULL; i++)
        free(pos_owned[i]);
    free(pos_owned);
    pos_owned = NULL;
}

/****************************************************************************/

int
main(int argc, char *argv[])
{
    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        puts("jsh " JSH_VERSION);
        return 0;
    }

    /* the shell's own arguments become the initial positional parameters */
    if (argc > 0) {
        pos_zero = argv[0];
        pos_params = argv + 1;
        pos_nparams = argc - 1;
    }

    port_init();
    terminal_mode = port_isatty();
    atexit(port_term_restore);

    while (!last_line) {
        drain_background();	/* collect finished background jobs */
        /*
         * Prompt only when input is interactive, so a script from a pipe or a
         * file gets none, and its captured output stays clean. port_isatty
         * reports this: a real terminal on a raw-tty platform, and the cooked
         * console on a platform whose host does the line editing.
         */
        if (terminal_mode)
            full_write(STDOUT_FILENO, prompt, strlen(prompt));
        if (xgetline() < 0) {
            break;
        }
        if (linebuf_len) {
            lexpos = linebuf;
            have_peek = 0;
            struct node *tree = p_program();
            execute_tree(tree, 0);
            arena_reset();
        }
    }

    return last_status;
}

#ifdef PORT_NEED_JSHMAIN
/* Alternate entry point for a platform whose loader calls jshmain, not main
 * (the JOS kernel's built-in registry). Enabled with -DPORT_NEED_JSHMAIN. */
int
jshmain(int argc, char **argv)
{
    return main(argc, argv);
}
#endif

/****************************************************************************/

static void
die(const char *reason)
{
    port_term_restore();
    puts(reason);
    exit(1);
}

/*
 * Write all n bytes to fd, resuming after a short write. Terminal and
 * diagnostic output is best effort, so any error just ends the loop. Consuming
 * write()'s result here keeps every caller free of the unused-result warning
 * without an empty cast.
 */
static void
full_write(int fd, const void *buf, size_t n)
{
    const char *p = buf;

    while (n > 0) {
        long w = port_write(fd, p, (long)n);

        if (w <= 0)
            break;
        p += (size_t)w;
        n -= (size_t)w;
    }
}

#ifndef PORT_SERIAL
/*
 * Announce a job started in the background by printing "[pid]\n". Built with a
 * small backward fill so it needs no printf, which keeps it usable on JOS. A
 * serial platform has no background, so this is left out there.
 */
static void
announce_bg(port_handle pid)
{
    char buf[24];
    unsigned long v = (unsigned long)pid;
    int i = (int)sizeof buf;

    buf[--i] = '\n';
    buf[--i] = ']';
    do {
        buf[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    buf[--i] = '[';
    full_write(STDOUT_FILENO, buf + i, sizeof buf - i);
}
#endif

static void
die_p(const char *reason)
{
    port_term_restore();
    perror(reason);
    exit(1);
}

static void
syntaxerror(const char *reason)
{
    puts(reason);
    longjmp(j_parser_top, 1);
}

/*****************************************************************************
 * getline implementation
 ****************************************************************************/

#ifdef PORT_HAS_RAW_TTY
/*
 * Raw-tty reader: the console has no line editing of its own, so jsh puts it in
 * raw mode (port_term_raw), echoes each byte as it arrives, and handles
 * backspace itself. Returns the line length, or <0 at EOF with nothing typed.
 */
static int
xgetline(void)
{
    unsigned len;
    int e;
    char c;
    char *p = linebuf;

    port_term_raw();
    for (len = 0; len < MAXLINE; ) {
        e = (int)port_read(STDIN_FILENO, &c, 1);
        if (e < 0) die_p("read");
        if (e == 0 || c == '\n' || c == '\r') { /* end on EOF, CR, or LF */
            if (e == 0) last_line = 1;
            if (terminal_mode)
                full_write(STDOUT_FILENO, crlf, 2);
            linebuf_len = len;
            *p = 0;
            port_term_restore();
            return (int)len;
        }
        if (c == '\b' || c == 127) { /* Backspace/Delete */
            if (len > 0) {
                len--;
                p--;
                if (terminal_mode)
                    full_write(STDOUT_FILENO, "\b \b", 3); /* destructive erase */
            }
            continue;
        }
        if (terminal_mode)
            full_write(STDOUT_FILENO, &c, 1); /* echo as the user types */
        *p++ = c;
        len++;
    }
    port_term_restore();

    die("overflow!");

    return -1;
}
#else
/*
 * Cooked reader: the host console already echoes and edits, and port_read
 * returns at a newline. Collect bytes into linebuf without raw mode or an echo
 * of our own, which would double up. EOF with nothing pending ends the shell.
 */
static int
xgetline(void)
{
    unsigned len = 0;
    int e;
    char c;

    for (;;) {
        e = (int)port_read(STDIN_FILENO, &c, 1);
        if (e < 0)
            die_p("read");
        if (e == 0) {			/* EOF */
            last_line = 1;
            if (len == 0)
                return -1;
            break;
        }
        if (c == '\n' || c == '\r')
            break;
        if (c == '\b' || c == 127) {	/* editing fallback */
            if (len > 0)
                len--;
            continue;
        }
        if (len < MAXLINE - 1)
            linebuf[len++] = c;
    }
    linebuf[len] = '\0';
    linebuf_len = len;
    return (int)len;
}
#endif

/*****************************************************************************
 * Bump Allocator
 ****************************************************************************/

static char arena[ARENA_SIZE];
static int arena_off;

static void *
arena_alloc(int size)
{
    void *p;
    size = (size + 3) & ~3; /* align to 4 */
    if (arena_off + size > ARENA_SIZE) {
        die("arena overflow");
        return NULL;
    }
    p = &arena[arena_off];
    arena_off += size;
    return p;
}

static void
arena_reset(void)
{
    arena_off = 0;
}

/* allocates from malloc/calloc in funcdef path, else from arena. */
static void *
node_alloc(int size)
{
    if (in_funcdef)
        return calloc(1, size);  /* lives forever */
    return arena_alloc(size);
}

/*
 * freetree
 *
 * WARNING: this should only be called on funcdef path allocated trees.
 *
 */
static void
freetree(struct node *n)
{
    int i;
    if (!n) return;

    /* check if our node is in the arena space */
    if ((char *)n >= arena && (char *)n < arena + ARENA_SIZE)
        die("BUG: freetree called on arena node");

    switch (n->type) {
    case N_CMD:
        /* NOTE: we require cmd.argv[] strings to be malloc() when in_funcdef */
        /* there's a hidden slot before the pointer, adjust */
        for (i = -1; i < n->cmd.argc; i++)
            free(n->cmd.argv[i]);
        free(n->cmd.argv - 1);
        break;
    case N_PIPE:
        freetree(n->pipe.left);
        n->pipe.left = NULL;
        freetree(n->pipe.right);
        n->pipe.right = NULL;
        break;
    case N_LIST:
        freetree(n->list.left);
        n->list.left = NULL;
        freetree(n->list.right);
        n->list.right = NULL;
        break;
    case N_BACK:
        freetree(n->back.cmd);
        n->back.cmd = NULL;
        break;
    case N_REDIR:
        /* NOTE: we require cmd.file string to be malloc() when in_funcdef */
        free(n->redir.file);
        freetree(n->redir.cmd);
        n->redir.cmd = NULL;
        break;
    case N_SUBSHELL:
        freetree(n->subshell.body);
        n->subshell.body = NULL;
        break;
    case N_IF:
        freetree(n->if_.cond);
        n->if_.cond = NULL;
        freetree(n->if_.then_body);
        n->if_.then_body = NULL;
        freetree(n->if_.else_body);
        n->if_.else_body = NULL;
        break;
    case N_WHILE:
        freetree(n->while_.cond);
        n->while_.cond = NULL;
        freetree(n->while_.body);
        n->while_.body = NULL;
        break;
    case N_FOR:
        /* NOTE: we require for_.var and for_.word to be allocated through
         * malloc() / node_alloc() respectively when in_funcdef. */
        free(n->for_.var);
        for (i = 0; i < n->for_.nwords; i++)
            free(n->for_.words[i]);
        free(n->for_.words);
        freetree(n->for_.body);
        n->for_.body = NULL;
        break;
    case N_ASSIGN:
        /* var and value share one allocation ("name\0value"); free once. */
        free(n->assign.var);
        freetree(n->assign.cmd);
        n->assign.cmd = NULL;
        break;
    case N_CASE: {
        struct node_case_item *it = n->case_.items, *nx;
        int j;

        free(n->case_.word);
        while (it != NULL) {
            nx = it->next;
            for (j = 0; it->patterns[j] != NULL; j++)
                free(it->patterns[j]);
            free(it->patterns);
            freetree(it->body);
            free(it);
            it = nx;
        }
        n->case_.items = NULL;
        break;
    }
    }

    free(n);
}

/*****************************************************************************
 * Utility functions
 ****************************************************************************/

static char *
xstrdup(const char *s)
{
    unsigned n = strlen(s) + 1;
    char *out = malloc(n);
    memcpy(out, s, n);
    return out;
}

/*****************************************************************************
 * Parser
 *
 * Each p_* function returns a struct node * allocated from the arena.
 * Returns NULL for empty productions.
 ****************************************************************************/

static int
is_redir(int tok)
{
    return tok == T_LESS || tok == T_GREAT || tok == T_DLESS || tok == T_DGREAT;
}

static int
is_terminator_keyword(int tok)
{
    return tok == T_THEN || tok == T_ELSE || tok == T_ELIF || tok == T_FI
        || tok == T_DO || tok == T_DONE || tok == T_ESAC || tok == T_RBRACE
        || tok == T_RPAREN || tok == T_EOF;
}

/*
 * A reserved word is only special in command position. Once a command name has
 * been read, a following reserved word is an ordinary argument (echo done
 * prints "done"), so the argument scanner accepts these as words. The lexer
 * left the word text in tok->str.
 */
static int
is_keyword_tok(int tok)
{
    return tok == T_IF || tok == T_THEN || tok == T_ELSE || tok == T_ELIF
        || tok == T_FI || tok == T_FOR || tok == T_IN || tok == T_WHILE
        || tok == T_UNTIL || tok == T_DO || tok == T_DONE || tok == T_CASE
        || tok == T_ESAC;
}

/*
 * p_program - top-level entry point
 *
 * program = ( list terminator )* EOF
 * terminator = '\n' | ';'
 *
 * In interactive mode, xgetline already consumed the newline,
 * so we parse lists separated by ';' until T_EOF.
 */
static struct node *
p_program(void)
{
    struct node *n;

    /* escape hatch for syntax errors
     * It probably leaks memory on some code paths!
     */
    if (setjmp(j_parser_top)) {
        return NULL;
    }

    n = p_list();

    expect(T_EOF, 0);

    return n;
}

/* Wrap a list in an N_BACK node, marking it to run in the background. */
static struct node *
node_back(struct node *cmd)
{
    struct node *n = node_alloc(sizeof(struct node_back));

    n->type = N_BACK;
    n->back.cmd = cmd;
    return n;
}

/*
 * p_list - compound list is composed of simple lists
 *
 * list         = simple_list ( terminator simple_list )* terminator?
 * terminator   = ';' | '&' | '\n'
 *
 * '&' terminates its list like ';' but marks it to run in the background: the
 * preceding simple_list is wrapped in an N_BACK node.
 */
static struct node *
p_list(void)
{
    int tok;
    struct node *left, *n;

    /*
     * A simple_list may be NULL without ending the list: a function definition
     * parses to no node (it registers the function as a side effect). Keep
     * going so the rest of the line, such as a call after "funcdef ; name", is
     * still parsed. A NULL node executes as a no-op.
     */
    left = p_simple_list();

    while ((tok = peek_token()) == T_SEMI || tok == T_NEWLINE ||
           tok == T_AMP) {
        next_token();
        if (tok == T_AMP)
            left = node_back(left);	/* run the preceding list async */
        if (is_terminator_keyword(peek_token()))
            break; /* trailing separator before keyword, don't build a list */
        n = node_alloc(sizeof(struct node_list));
        n->type = N_LIST;
        n->list.op = T_SEMI;
        n->list.left = left;
        n->list.right = p_simple_list();
        left = n;
        // do we need? if (!n->list.right) break;
    }

    return left;
}

/*
 * p_simple_list -
 *
 * simple_list  = pipeline ( ('&&' | '||') pipeline )*
 */
static struct node *
p_simple_list(void)
{
    struct node *left, *n;
    int tok;

    left = p_pipeline();

    while ((tok = peek_token()) == T_AND || tok == T_OR) {
        next_token();
        n = node_alloc(sizeof(struct node_list));
        n->type = N_LIST;
        n->list.op = tok;
        n->list.left = left;
        n->list.right = p_pipeline();
        left = n;
    }

    return left;
}

/*
 * p_pipeline -
 *
 * pipeline     = command ( '|' command )*
 *
 */
static struct node *
p_pipeline(void)
{
    struct node *left, *n;

    left = p_command();

    while (peek_token() == T_PIPE) {
        next_token();
        n = node_alloc(sizeof(struct node_pipe));
        n->type = N_PIPE;
        n->pipe.left = left;
        n->pipe.right = p_command();
        left = n;
    }

    return left;
}

/*
 * p_command -
 *
 * command      = simple_cmd | compound_cmd | funcdef
 *
 */
static struct node *
p_command(void)
{
    struct node *n = p_compound_cmd();
    if (!n)
        n = p_simple_cmd_or_funcdef();

    return n;
}

/*
 * p_simple_cmd_or_funcdef - simple_cmd, assignment, and funcdef in one function.
 *
 * simple_cmd   = (assignment)* (word)* (redir)*
 * assignment   = NAME '=' word
 * funcdef      = NAME '(' ')' '{' list '}'
 *
 */
/* Is w a NAME=value assignment word? NAME is a portable variable name. */
static int
is_assignment_word(const char *w)
{
    int i;

    if (w == NULL || !(isalpha((unsigned char)w[0]) || w[0] == '_'))
        return 0;
    for (i = 1; isalnum((unsigned char)w[i]) || w[i] == '_'; i++)
        ;
    return w[i] == '=';
}

/*
 * Parse a simple command given its first word (argv[0]) already in hand, plus
 * its arguments and redirections. Returns the head node: an N_CMD, possibly
 * wrapped in one or more N_REDIR nodes.
 */
static struct node *
p_simple_cmd_from(char *first)
{
    struct node_cmd *cmd;
    struct node *head;
    int tok, fd = -1;

    cmd = node_alloc(sizeof(*cmd));
    head = (struct node *)cmd;
    cmd->type = N_CMD;
    cmd->argc = 1;
    cmd->argv = node_alloc(sizeof(*cmd->argv) * (MAXARGS + 2));
    /* there's a secret empty slot at the beginning for a /bin/sh prefix */
    cmd->argv[0] = NULL;
    cmd->argv++;
    cmd->argv[0] = first;

    for (;;) {
        tok = peek_token();
        if (tok == T_WORD && isdigit(peek_tok.str[0])) {
            next_token();
            char *numstr = cur_tok.str;
            if (is_redir(peek_token())) {
                fd = atoi(numstr);
                tok = peek_token();
                goto redir;
            }
            /* not a redirect number, treat it as an argument. */
            if (cmd->argc < MAXARGS - 1)
                cmd->argv[cmd->argc++] = numstr;
        } else if (tok == T_WORD || is_keyword_tok(tok)) {
            /* a reserved word past the command name is a plain argument */
            next_token();
            if (cmd->argc < MAXARGS - 1)
                cmd->argv[cmd->argc++] = cur_tok.str;
        } else if (is_redir(tok)) {

        /* build redirection chain while we parse command arguments:
         *
         * redir        = ('<' | '>' | '>>' | '<<') word
         *              | NUMBER ('<' | '>' | '>>') word
         *
         *
         * this inserts N_REDIR and wraps the current head (N_CMD or N_REDIR)
         */
redir:
            next_token();
            expect(T_WORD, 0);
            char *file = cur_tok.str;

            struct node_redir *redir = node_alloc(sizeof(*redir));
            redir->type = N_REDIR;
            redir->rtype = tok;
            redir->fd = fd;
            redir->file = file;
            redir->cmd = head;
            head = (struct node *)redir;
            fd = -1;
        } else {
            break;
        }
    }
    cmd->argv[cmd->argc] = NULL;

    return head;
}

static struct node *
p_simple_cmd_or_funcdef(void)
{
    char *first;
    int tok;

    if (peek_token() != T_WORD) return NULL;
    next_token();
    first = cur_tok.str;

    tok = peek_token();

    /* funcdef - NAME '(' is the start of a funcdef */
    if (tok == T_LPAREN) {
        /* first is a stable, terminated copy from the lexer, so "name()"
         * written with no space works without patching linebuf here. */
        next_token();
        expect(T_RPAREN, 0);
        expect(T_LBRACE, 0);
        in_funcdef = 1;
        newfunc(first, p_list());
        expect(T_RBRACE, 0);
        in_funcdef = 0;
        return NULL;
    }

    /*
     * Leading assignments: one or more NAME=value words in command position,
     * then an optional command. Build a chain of N_ASSIGN whose innermost cmd
     * is that command, or NULL for a bare assignment. Executed, each sets a
     * shell variable; a trailing command then runs with them in effect.
     */
    if (is_assignment_word(first)) {
        struct node *head = NULL;
        struct node **tail = &head;
        char *w = first;

        for (;;) {
            char *eq = strchr(w, '=');
            struct node_assign *a = node_alloc(sizeof(*a));

            *eq = '\0';		/* split the owned word copy: "name\0value" */
            a->type = N_ASSIGN;
            a->var = w;
            a->value = eq + 1;
            a->cmd = NULL;
            *tail = (struct node *)a;
            tail = &a->cmd;

            if (peek_token() == T_WORD && is_assignment_word(peek_tok.str)) {
                next_token();
                w = cur_tok.str;
                continue;
            }
            break;
        }
        /* an optional command follows the assignments */
        tok = peek_token();
        if (tok == T_WORD || is_keyword_tok(tok)) {
            next_token();
            *tail = p_simple_cmd_from(cur_tok.str);
        }
        return head;
    }

    return p_simple_cmd_from(first);
}

/*
 * p_compound_cmd -
 *
 * compound_cmd = if_cmd | while_cmd | for_cmd | case_cmd
 *              | '{' list '}' | '(' list ')'
 *
 */
static struct node *
p_compound_cmd(void)
{
    int tok = peek_token();

    if (tok == T_IF) { return p_if_cmd(); }
    else if (tok == T_WHILE || tok == T_UNTIL) { return p_while_cmd(); }
    else if (tok == T_FOR) { return p_for_cmd(); }
    else if (tok == T_CASE) { return p_case_cmd(); }
    else if (tok == T_LBRACE) {
        next_token();
        struct node *n = p_list();
        expect(T_RBRACE, 0);
        return n;
    } else if (tok == T_LPAREN) {
        next_token();
        struct node *n = node_alloc(sizeof(struct node_subshell));
        n->type = N_SUBSHELL;
        n->subshell.body = p_list();
        expect(T_RPAREN, 0);
        return n;
    }
    return NULL;
}

/*
 * p_subbody_if - helper function for p_if_cmd
 *
 * effectively we've altered the grammar in this way:
 *
 * if_subbody   = list ';' 'then' list ';'
 * if_cmd       = 'if' if_subbody
 *                ('elif' if_subbody)*
 *                ('else' list ';')? 'fi'
 */
static struct node *
p_subbody_if(void)
{
    struct node *cond = p_list();
    expect(T_THEN, 0);
    struct node *body = p_list();

    struct node *n = node_alloc(sizeof(struct node_if));
    n->type = N_IF;
    n->if_.cond = cond;
    n->if_.then_body = body;
    n->if_.else_body = NULL;

    return n;
}

/*
 * p_if_cmd - if statements.
 *
 * if_cmd       = 'if' list ';' 'then' list ';'
 *                ('elif' list ';' 'then' list ';')*
 *                ('else' list ';')? 'fi'
 * if list ; then list ; fi
 * if list ; then list ; else list ; fi
 * if list ; then list ; elif list ; then list ; fi
 * if list ; then list ; elif list ; then list ; else list ; fi
 *
 */
static struct node *
p_if_cmd(void)
{
    int tok = peek_token();

    if (tok != T_IF) return NULL; /* not an if statement */
    next_token();

    /* for 'elif', chain T_IF like a linked list */
    struct node *head, *tail;
    head = tail = p_subbody_if();

    while ((tok = peek_token()) == T_ELIF) {
        next_token();
        struct node *elif = p_subbody_if();
        tail->if_.else_body = elif;
        tail = elif;
    }

    if (tok == T_ELSE) {
        next_token();
        tail->if_.else_body = p_list();
    }

    expect(T_FI, 0);

    return head;
}

/*
 * p_while_cmd - while loops.
 *
 * while_cmd    = 'while' list ';' 'do' list ';' 'done'
 *
 */
static struct node *
p_while_cmd(void)
{
    int tok = peek_token();

    if (tok != T_WHILE && tok != T_UNTIL)
        return NULL; /* not a while or until statement */
    next_token();

    struct node *cond = p_list();
    expect(T_DO, "missing do in while");
    struct node *body = p_list();
    expect(T_DONE, "missing done in while");

    struct node *n = node_alloc(sizeof(struct node_while));
    n->type = N_WHILE;
    n->while_.negate = (tok == T_UNTIL);
    n->while_.cond = cond;
    n->while_.body = body;

    return n;
}

/*
 * p_for_cmd - for loops....
 *
 * for_cmd      = 'for' NAME ('in' word*)? ';' 'do' list ';' 'done'
 *
 */
static struct node *
p_for_cmd(void)
{
    int tok = peek_token();

    if (tok != T_FOR) return NULL; /* not a while statement */
    next_token();

    /* This shell plays a little loose with the rules.
     * NAME should only be a valid identified, so "ab" is not something we
     * should have supported, but we do.
     * What doesn't work is are keywords, you can use identifies like if,
     * while, do, done, ...
     */

    expect(T_WORD, "no valid identifier in for");
    char *name = cur_tok.str;

    // TODO: make 'in' optional? is that really necessary?
    expect(T_IN, 0);

    char **words = node_alloc(sizeof(*words) * MAXARGS);
    int nwords = 0;

    while (nwords < MAXARGS && (tok = peek_token()) == T_WORD) {
        next_token();
        words[nwords++] = cur_tok.str;
    }

    expect(T_SEMI, "missing ; in for");
    expect(T_DO, "missing do in for");
    struct node *body = p_list();
    expect(T_DONE, "missing done in for");

    struct node *n = node_alloc(sizeof(struct node_for));
    n->type = N_FOR;
    n->for_.var = name;
    n->for_.words = words;
    n->for_.nwords = nwords;
    n->for_.body = body;

    return n;
}

/*
 * p_case_cmd - case/esac statement.
 *
 * case_cmd     = 'case' word 'in' (pattern ')' list ';;')* 'esac'
 *
 */
static struct node *
p_case_cmd(void)
{
    struct node *n;
    struct node_case_item *items = NULL, **itail = &items;
    char *word;
    int tok;

    next_token();			/* consume 'case' */
    expect(T_WORD, "case: expected word");
    word = cur_tok.str;
    expect(T_IN, "case: expected 'in'");

    while ((tok = peek_token()) == T_SEMI || tok == T_NEWLINE)
        next_token();

    /* clause = ['('] pattern ('|' pattern)* ')' list [';;'] */
    while ((tok = peek_token()) != T_ESAC && tok != T_EOF) {
        struct node_case_item *item = node_alloc(sizeof(*item));
        char **pats = node_alloc(sizeof(char *) * (MAXARGS + 1));
        int np = 0;

        item->next = NULL;
        item->body = NULL;
        item->patterns = pats;

        if (peek_token() == T_LPAREN)	/* optional leading '(' */
            next_token();

        for (;;) {
            tok = peek_token();
            if (tok != T_WORD && !is_keyword_tok(tok))
                break;
            next_token();
            if (np < MAXARGS)
                pats[np++] = cur_tok.str;
            if (peek_token() == T_PIPE) {
                next_token();
                continue;
            }
            break;
        }
        pats[np] = NULL;
        expect(T_RPAREN, "case: expected ')'");

        item->body = p_list();		/* runs until ';;' or 'esac' */

        *itail = item;
        itail = &item->next;

        if (peek_token() == T_DSEMI) {
            next_token();
            while ((tok = peek_token()) == T_SEMI || tok == T_NEWLINE)
                next_token();
        } else {
            break;			/* last clause may drop ';;' before esac */
        }
    }

    expect(T_ESAC, "case: expected 'esac'");

    n = node_alloc(sizeof(struct node_case));
    n->type = N_CASE;
    n->case_.word = word;
    n->case_.items = items;
    return n;
}

/*****************************************************************************
 * Lexer
 *
 * Scans linebuf via lexpos.  Tokens point into linebuf - words are
 * null-terminated in place (we can mutate linebuf since xgetline
 * already copied the input).
 ****************************************************************************/

static int
is_meta(char c)
{
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>'
        || c == '(' || c == ')' || c == '{' || c == '}' || c == '\n';
}

/*
 * lex_one - scan one token starting at lexpos, fill in tok.
 * Returns the token type.
 */
static enum toktype
lex_one(struct token *tok)
{
    char *s;

    /* skip whitespace (but not newline) */
    while (*lexpos == ' ' || *lexpos == '\t')
        lexpos++;

    /* A '#' in command position starts a comment that runs to end of line. The
     * newline itself stays, so it still terminates the statement. A '#' inside
     * a word (foo#bar) is collected by the word scanner and never reaches here. */
    if (*lexpos == '#') {
        while (*lexpos && *lexpos != '\n')
            lexpos++;
        return lex_one(tok);
    }

    s = lexpos;

    if (*s == '\0') {
        tok->type = T_EOF;
        tok->str = NULL;
        return T_EOF;
    }

    /* two-character tokens - check these first */
    if (s[0] == '&' && s[1] == '&') {
        tok->type = T_AND;
        tok->str = s;
        lexpos += 2;
        return T_AND;
    }
    if (s[0] == '|' && s[1] == '|') {
        tok->type = T_OR;
        tok->str = s;
        lexpos += 2;
        return T_OR;
    }
    if (s[0] == ';' && s[1] == ';') {
        tok->type = T_DSEMI;
        tok->str = s;
        lexpos += 2;
        return T_DSEMI;
    }
    if (s[0] == '>' && s[1] == '>') {
        tok->type = T_DGREAT;
        tok->str = s;
        lexpos += 2;
        return T_DGREAT;
    }
    if (s[0] == '<' && s[1] == '<') {
        tok->type = T_DLESS;
        tok->str = s;
        lexpos += 2;
        return T_DLESS;
    }

    /* single-character tokens */
    switch (*s) {
    case '|':  tok->type = T_PIPE;    tok->str = s; lexpos++; return T_PIPE;
    case '&':  tok->type = T_AMP;     tok->str = s; lexpos++; return T_AMP;
    case ';':  tok->type = T_SEMI;    tok->str = s; lexpos++; return T_SEMI;
    case '<':  tok->type = T_LESS;    tok->str = s; lexpos++; return T_LESS;
    case '>':  tok->type = T_GREAT;   tok->str = s; lexpos++; return T_GREAT;
    case '(':  tok->type = T_LPAREN;  tok->str = s; lexpos++; return T_LPAREN;
    case ')':  tok->type = T_RPAREN;  tok->str = s; lexpos++; return T_RPAREN;
    case '{':  tok->type = T_LBRACE;  tok->str = s; lexpos++; return T_LBRACE;
    case '}':  tok->type = T_RBRACE;  tok->str = s; lexpos++; return T_RBRACE;
    case '\n': tok->type = T_NEWLINE; tok->str = s; lexpos++; return T_NEWLINE;
    }

    /* word - collect until whitespace or metacharacter */
    tok->type = T_WORD;
    tok->str = s;
    while (*lexpos && *lexpos != ' ' && *lexpos != '\t' && !is_meta(*lexpos)) {
        if (*lexpos == '$' && lexpos[1] == '(') {
            /*
             * $(...) and $((...)) hold parens that are ordinary metacharacters
             * elsewhere, so absorb the whole construct into the word by depth
             * rather than letting the '(' end it. Expansion handles it later.
             */
            int depth = 1;
            lexpos += 2;
            if (*lexpos == '(') { lexpos++; depth = 2; }
            while (*lexpos && depth > 0) {
                if (*lexpos == '(') depth++;
                else if (*lexpos == ')') depth--;
                lexpos++;
            }
        } else if (*lexpos == '$' && lexpos[1] == '{') {
            /* ${NAME}: absorb through the closing brace */
            lexpos += 2;
            while (*lexpos && *lexpos != '}')
                lexpos++;
            if (*lexpos == '}')
                lexpos++;
        } else if (*lexpos == '\\' && lexpos[1]) {
            lexpos += 2;    /* skip escaped char */
        } else if (*lexpos == '\'') {
            lexpos++;   /* skip opening quote */
            while (*lexpos && *lexpos != '\'')
                lexpos++;
            if (*lexpos == '\'')
                lexpos++;
        } else if (*lexpos == '"') {
            lexpos++;   /* skip opening quote */
            while (*lexpos && *lexpos != '"') {
                if (*lexpos == '\\' && lexpos[1])
                    lexpos++;
                lexpos++;
            }
            if (*lexpos == '"')
                lexpos++;
        } else {
            lexpos++;
        }
    }

    int len = lexpos - s;

    /*
     * Copy the word to stable storage rather than pointing into linebuf.
     * A word that abuts a metacharacter, as the "cond" in "cond; then",
     * then keeps its own terminator without clobbering the metacharacter the
     * next token still needs. node_alloc draws from the arena, or from malloc
     * inside a funcdef, matching how the rest of the tree is owned. The
     * delimiter is left in place; the next scan skips leading whitespace.
     */
    tok->str = node_alloc(len + 1);
    memcpy(tok->str, s, len);
    tok->str[len] = '\0';

    /* check for keywords. quoted strings won't match these keywords. */
    if (len == 2 && !memcmp(s, "if", 2)) {
        return tok->type = T_IF;
    } else if (len == 4 && !memcmp(s, "then", 4)) {
        return tok->type = T_THEN;
    } else if (len == 4 && !memcmp(s, "else", 4)) {
        return tok->type = T_ELSE;
    } else if (len == 4 && !memcmp(s, "elif", 4)) {
        return tok->type = T_ELIF;
    } else if (len == 2 && !memcmp(s, "fi", 2)) {
        return tok->type = T_FI;
    } else if (len == 3 && !memcmp(s, "for", 3)) {
        return tok->type = T_FOR;
    } else if (len == 2 && !memcmp(s, "in", 2)) {
        return tok->type = T_IN;
    } else if (len == 5 && !memcmp(s, "while", 5)) {
        return tok->type = T_WHILE;
    } else if (len == 5 && !memcmp(s, "until", 5)) {
        return tok->type = T_UNTIL;
    } else if (len == 4 && !memcmp(s, "case", 4)) {
        return tok->type = T_CASE;
    } else if (len == 4 && !memcmp(s, "esac", 4)) {
        return tok->type = T_ESAC;
    } else if (len == 2 && !memcmp(s, "do", 2)) {
        return tok->type = T_DO;
    } else if (len == 4 && !memcmp(s, "done", 4)) {
        return tok->type = T_DONE;
    }

    return T_WORD;
}

/*
 * next_token - advance to the next token, return its type.
 * The token is stored in cur_tok.
 */
static int
next_token(void)
{
    if (have_peek) {
        cur_tok = peek_tok;
        have_peek = 0;
        return cur_tok.type;
    }
    return lex_one(&cur_tok);
}

/*
 * peek_token - look at the next token without consuming it.
 * Returns the token type.
 */
static int
peek_token(void)
{
    if (!have_peek) {
        lex_one(&peek_tok);
        have_peek = 1;
    }
    return peek_tok.type;
}

/*
 * expect - consume a token of the given type, or die
 */
static void
expect(int type, const char *reason)
{
    next_token();
    if (cur_tok.type != type)
        syntaxerror(reason ? reason : "expected token is missing");
}

/*****************************************************************************
 * Symbol table - functions, etc
 ****************************************************************************/

static struct func *
newfunc(const char *name, struct node *body)
{
    struct func *f = malloc(sizeof(*f));
    f->name = xstrdup(name);
    f->body = body;
    delfunc(name);
    f->next = func_head;
    return func_head = f;
}

static struct func *
findfunc(const char *name)
{
    struct func *cur = func_head;
    while (cur) {
        if (strcmp(cur->name, name) == 0) return cur;
        cur = cur->next;
    }
    return NULL;
}

static void
freefunc(struct func *func)
{
    free(func->name);
    func->name = NULL;
    freetree(func->body);
    func->body = NULL;
    free(func);
}

static int
delfunc(const char *name)
{
    struct func **last = &func_head, *cur;

    while ((cur = *last)) {
        if (strcmp(cur->name, name) == 0) {
            *last = cur->next;
            cur->next = NULL;
            freefunc(cur);
            return 1;
        }
        last = &(*last)->next;
    }

    return 0; /* not found */
}

/*****************************************************************************
 * Variables and environment
 ****************************************************************************/

static struct var *
alloc_var(const char *var, const char *value)
{
    size_t varlen = strlen(var) + 1;
    size_t valuelen = strlen(value) + 1;
    struct var *v = malloc(sizeof(*v) + varlen + valuelen);
    v->next = NULL;
    memcpy(v->data, var, varlen);
    memcpy(v->data + varlen, value, valuelen);
    return v;
}

static void
free_var(struct var *v)
{
    free(v);
}

static inline void
extract_var(struct var *v, const char **var_out, const char **value_out)
{
    const char *data = v->data;
    if (var_out) *var_out = data;
    size_t varlen = strlen(data);
    if (value_out) *value_out = data + varlen + 1;
}

/*
 *
 */
static void
push_local_var_frame(void)
{
    if (!var_frame_head) { die("bug in var_frame"); return; }
    struct var_frame *frame = malloc(sizeof(*frame));
    frame->head = NULL;
    frame->next = var_frame_head;
    var_frame_head = frame;
}

/*
 *
 */
static void
pop_local_var_frame(void)
{
    struct var_frame *frame = var_frame_head;
    if (frame == &var_frame_global) return; /* refuse to destroy global frame */
    if (!var_frame_head) { die("bug in var_frame"); return; }

    var_frame_head = frame->next; /* unlink */
    frame->next = NULL;

    /* free vars */
    struct var *var;
    while ((var = frame->head)) {
        struct var *next = var->next;
        free_var(var);
        frame->head = next;
    }
    free(frame);
}

/*
 * _set_frame_var - internal function to set a variable in a frame.
 */
static void
_set_frame_var(const char *var, const char *value, struct var_frame *frame)
{
    struct var **last = &frame->head, *cur;
    const char *name;
    struct var *newvar = alloc_var(var, value);

    while ((cur = *last)) {
        extract_var(cur, &name, NULL);
        if (strcmp(name, var) == 0) {
            /* replace cur with newvar */
            *last = newvar;
            newvar->next = cur->next;
            cur->next = NULL;
            free_var(cur);
            return;
        }
        last = &(*last)->next;
    }

    /* not found - so we can insert it into the frame. */
    newvar->next = frame->head;
    frame->head = newvar;
}

/*
 * set_local_var - write variable to the local frame
 */
static void
set_local_var(const char *var, const char *value)
{
    _set_frame_var(var, value, var_frame_head);
}

/*
 * get_var - walk frames and find a variable's value.
 *
 * return NULL if the variable is not found.
 */
static const char *
get_var(const char *var)
{
    struct var_frame *frame;

    for (frame = var_frame_head; frame; frame = frame->next) {
        struct var *v;
        for (v = frame->head; v; v = v->next) {
            const char *name, *value;
            extract_var(v, &name, &value);
            if (strcmp(name, var) == 0)
                return value;
        }
    }

    return NULL;
}

/*
 * find_var_frame - the innermost frame that already defines var, or NULL.
 */
static struct var_frame *
find_var_frame(const char *var)
{
    struct var_frame *frame;

    for (frame = var_frame_head; frame; frame = frame->next) {
        struct var *v;
        for (v = frame->head; v; v = v->next) {
            const char *name;
            extract_var(v, &name, NULL);
            if (strcmp(name, var) == 0)
                return frame;
        }
    }

    return NULL;
}

/*
 * set_var - assign to var where it is already defined, else create it global.
 *
 * A plain assignment updates a variable in the nearest frame that already
 * holds it, so an assignment after "local x" writes the local rather than a
 * global. A name not declared anywhere lands in the global frame, so ordinary
 * assignments outside a function stay global as before.
 */
static void
set_var(const char *var, const char *value)
{
    struct var_frame *frame = find_var_frame(var);

    _set_frame_var(var, value, frame ? frame : &var_frame_global);
    /* An exported variable keeps a copy in the process environment, which a
     * spawned child inherits. A name already there is exported, so a later
     * assignment must update it. */
    if (port_getenv(var) != NULL)
        port_setenv(var, value);
}

/*
 * export_var - copy a shell variable into the process environment.
 *
 * A name already in the environment stays exported: a plain assignment to it
 * (set_var) keeps the environment copy current. With no shell value and none in
 * the environment, the name is exported empty, so a value assigned later takes
 * effect.
 */
static void
export_var(const char *name)
{
    const char *val = get_var(name);

    if (val == NULL)
        val = port_getenv(name);
    port_setenv(name, val ? val : "");
}

/*****************************************************************************
 * Arithmetic evaluation for $(( expr ))
 *
 * A small recursive-descent integer evaluator. Precedence, high to low:
 * unary +/-, * / %, binary + -, relational < <= > >=, equality == !=.
 * A bare identifier is a variable reference (its value read with get_var and
 * parsed as an integer, 0 if unset). Division or modulo by zero yields 0.
 * Parsing stops at the first character it cannot consume, e.g. the ')' that
 * closes the expression, so the caller need not pre-terminate the substring.
 ****************************************************************************/
static const char *arith_p;

static void
arith_skip(void)
{
    while (*arith_p == ' ' || *arith_p == '\t')
        arith_p++;
}

static int arith_expr(void);

static int
arith_primary(void)
{
    int v;

    arith_skip();
    if (*arith_p == '(') {
        arith_p++;
        v = arith_expr();
        arith_skip();
        if (*arith_p == ')')
            arith_p++;
        return v;
    }
    if (*arith_p == '-') {
        arith_p++;
        return -arith_primary();
    }
    if (*arith_p == '+') {
        arith_p++;
        return arith_primary();
    }
    if (isdigit((unsigned char)*arith_p)) {
        v = 0;
        while (isdigit((unsigned char)*arith_p)) {
            v = v * 10 + (*arith_p - '0');
            arith_p++;
        }
        return v;
    }
    if (isalpha((unsigned char)*arith_p) || *arith_p == '_') {
        char name[MAXVARNAME];
        int i = 0;
        const char *val;

        while ((isalnum((unsigned char)*arith_p) || *arith_p == '_')
               && i < MAXVARNAME - 1)
            name[i++] = *arith_p++;
        name[i] = '\0';
        val = get_var(name);
        return val ? atoi(val) : 0;
    }
    return 0;
}

static int
arith_mul(void)
{
    int v = arith_primary(), d;

    for (;;) {
        arith_skip();
        if (*arith_p == '*') {
            arith_p++;
            v *= arith_primary();
        } else if (*arith_p == '/') {
            arith_p++;
            d = arith_primary();
            v = d ? v / d : 0;
        } else if (*arith_p == '%') {
            arith_p++;
            d = arith_primary();
            v = d ? v % d : 0;
        } else
            break;
    }
    return v;
}

static int
arith_add(void)
{
    int v = arith_mul();

    for (;;) {
        arith_skip();
        if (*arith_p == '+') {
            arith_p++;
            v += arith_mul();
        } else if (*arith_p == '-') {
            arith_p++;
            v -= arith_mul();
        } else
            break;
    }
    return v;
}

static int
arith_rel(void)
{
    int v = arith_add();

    for (;;) {
        arith_skip();
        if (arith_p[0] == '<' && arith_p[1] == '=') {
            arith_p += 2;
            v = v <= arith_add();
        } else if (arith_p[0] == '>' && arith_p[1] == '=') {
            arith_p += 2;
            v = v >= arith_add();
        } else if (arith_p[0] == '<') {
            arith_p++;
            v = v < arith_add();
        } else if (arith_p[0] == '>') {
            arith_p++;
            v = v > arith_add();
        } else
            break;
    }
    return v;
}

static int
arith_expr(void)
{
    int v = arith_rel();

    for (;;) {
        arith_skip();
        if (arith_p[0] == '=' && arith_p[1] == '=') {
            arith_p += 2;
            v = v == arith_rel();
        } else if (arith_p[0] == '!' && arith_p[1] == '=') {
            arith_p += 2;
            v = v != arith_rel();
        } else
            break;
    }
    return v;
}

static int
arith_eval(const char *expr)
{
    arith_p = expr;
    return arith_expr();
}

/*****************************************************************************
 * Command substitution $(command)
 ****************************************************************************/
#define CMDSUB_MAX 4096

/*
 * Run shell text and capture its stdout, for $(command). The text is parsed
 * into a tree (the lexer no longer mutates its input, so it can scan this
 * string directly), then run with fd 1 redirected into a pipe. The output is
 * capped at CMDSUB_MAX bytes with trailing newlines stripped, as command
 * substitution requires. It runs synchronously, so a command whose output
 * exceeds the pipe buffer before it exits would hang; substitutions are meant
 * to be small.
 */
static char *
capture_command(const char *text)
{
    char *save_lexpos = lexpos;
    struct token save_cur = cur_tok, save_peek = peek_tok;
    int save_have = have_peek;
    struct node *tree;
    char *out;
    int total = 0, r;

    /* parse the substitution text with a saved/restored lexer state */
    lexpos = (char *)text;
    have_peek = 0;
    tree = p_list();
    lexpos = save_lexpos;
    cur_tok = save_cur;
    peek_tok = save_peek;
    have_peek = save_have;

    out = arena_alloc(CMDSUB_MAX);
    out[0] = '\0';

#ifdef PORT_SERIAL
    /*
     * No pipe on a serial platform: run the body with stdout to a temporary
     * file, then read the file back. The body runs to completion before the
     * read, so any output size is fine.
     */
    {
        char tmp[JSH_TMPMAX];
        int wfd, rfd, save1;

        if (!port_tmpname(tmp, sizeof tmp))
            return out;
        wfd = port_open_write(tmp, 0);
        if (wfd < 0)
            return out;
        save1 = port_dup(1);
        port_dup2(wfd, 1);
        port_close(wfd);
        execute_tree(tree, 0);
        port_dup2(save1, 1);
        port_close(save1);
        rfd = port_open_read(tmp);
        if (rfd >= 0) {
            while (total < CMDSUB_MAX - 1 &&
                   (r = (int)port_read(rfd, out + total, CMDSUB_MAX - 1 - total)) > 0)
                total += r;
            port_close(rfd);
        }
        port_remove(tmp);
    }
#else
  {
    int p[2];

    if (port_pipe(p) < 0)
        return out;

#ifdef PORT_SELF_FD_REBIND
    /*
     * The shell can rebind its own fd 1 onto the pipe, so run the whole body in
     * place with stdout captured, then drain. A command that forks or spawns
     * inside inherits the redirected fd 1.
     */
    {
        int save1 = port_dup(1);

        port_dup2(p[1], 1);
        port_close(p[1]);
        execute_tree(tree, 0);
        port_dup2(save1, 1);	/* write end now closed: the reader sees EOF */
        port_close(save1);
    }
    while (total < CMDSUB_MAX - 1 &&
           (r = (int)port_read(p[0], out + total, CMDSUB_MAX - 1 - total)) > 0)
        total += r;
    port_close(p[0]);
#else
    /*
     * No self-rebind: a spawned child's fds come only from the map passed to
     * port_spawn. Spawn a simple command with its stdout on the pipe, draining
     * as it writes so a large output never deadlocks. Run a compound body in
     * place with port_cmdsub_out routing each spawned child's stdout to the
     * pipe; its output must fit the pipe buffer, since the shell drains after.
     */
    {
        struct node *inner = tree;

        while (inner != NULL && inner->type == N_REDIR)
            inner = inner->redir.cmd;
        if (inner != NULL && inner->type == N_CMD) {
            int base[3] = { -1, -1, -1 };
            char chunk[512];
            port_handle h;

            base[1] = p[1];
            h = spawn_stage(tree, base);
            port_close(p[1]);
            while ((r = (int)port_read(p[0], chunk, sizeof chunk)) > 0) {
                int room = CMDSUB_MAX - 1 - total;
                if (room > 0) {
                    int nb = r < room ? r : room;
                    memcpy(out + total, chunk, (unsigned)nb);
                    total += nb;
                }
            }
            port_close(p[0]);
            if (h > 0) {
                int ws;
                port_wait(h, &ws);
            }
        } else {
            port_cmdsub_out(p[1]);
            execute_tree(tree, 0);
            port_cmdsub_out(-1);
            port_close(p[1]);
            while (total < CMDSUB_MAX - 1 &&
                   (r = (int)port_read(p[0], out + total, CMDSUB_MAX - 1 - total)) > 0)
                total += r;
            port_close(p[0]);
        }
    }
#endif /* PORT_SELF_FD_REBIND */
  }
#endif /* PORT_SERIAL */

    while (total > 0 && out[total - 1] == '\n')
        total--;			/* strip trailing newlines */
    out[total] = '\0';
    return out;
}

/*
 * expand_string - expand variables and process quoting in a word.
 *
 * Quoting rules:
 * - Single quotes '...' -- copy literally, no expansion
 * - Double quotes "..." -- expand $var inside, literal everything else
 * - Backslash \x -- copy x literally (outside single quotes)
 * - $NAME, ${NAME} -- expand variable
 * - $? -- last exit status
 * - $$ -- shell pid
 * - $0-$9, ${N} -- positional parameters ($0 is the shell or function name)
 * - $#, ${#} -- number of positional parameters
 * - $@ / $* -- all positional parameters (field-split when unquoted; emitted
 *   directly rather than through a single value, since they span several words)
 * - $(cmd) -- command substitution; $((expr)) -- arithmetic
 * - $NAME, ${NAME} -- shell variable
 * - Everything else -- copy through
 *
 * Returns arena-allocated expanded string.
 */
static char *
expand_core(const char *start, char **maskp)
{
    unsigned baselen = 256, plen;
    char *base, *mask, *p;
    const char *s;
    unsigned quoting; /* 0 = no quote, 1 = single quote, 2 = double quote */
    char name_buf[MAXVARNAME];
    char num_buf[12]; /* enough for "-2147483648\0" */
    const char *value;
    int namelen;

restart:
    s = start;
    base = arena_alloc(baselen);
    mask = maskp ? arena_alloc(baselen) : NULL;
    p = base;
    plen = baselen;
    quoting = 0;
    /*
     * EMITF records, alongside each byte, whether it may be split on IFS:
     * only bytes from an unquoted expansion (flag 1). Literal and quoted bytes
     * (flag 0) never split. Callers that do not split pass maskp NULL.
     */
#define NEED(n) do { if (plen <= (unsigned)(n)) { baselen *= 2; goto restart; } } while(0)
#define EMITF(c, f) do { NEED(1); if (mask) mask[p - base] = (f); *p++ = (c); plen--; } while(0)
#define EMIT(c) EMITF((c), 0)

    while (*s) {
        /* single quote toggle -- not inside double quotes */
        if (*s == '\'' && quoting != 2) {
            quoting = (quoting == 1) ? 0 : 1;
            s++;
        } else if (*s == '"' && quoting != 1) { /* double quote toggle -- not inside single quotes */
            quoting = (quoting == 2) ? 0 : 2;
            s++;
        } else if (quoting == 1) { /* inside single quotes, everything is literal */
            EMIT(*s);
            s++;
        } else if (*s == '\\' && s[1]) { /* backslash escape -- outside single quotes */
            s++;
            EMIT(*s);
            s++;
        } else if (*s == '$') { /* variable expansion */
            s++;
            value = NULL;

            if (*s == '?') {
                /* $? -- last exit status */
                snprintf(num_buf, sizeof(num_buf), "%d", last_status);
                value = num_buf;
                s++;
            } else if (*s == '$') {
                /* $$ -- shell pid */
                snprintf(num_buf, sizeof(num_buf), "%d", port_getpid());
                value = num_buf;
                s++;
            } else if (s[0] == '(' && s[1] == '(') {
                /* $((expr)) -- arithmetic. Evaluate, then skip past the
                 * matching )) by tracking paren depth from 2. */
                int depth = 2;
                s += 2;
                snprintf(num_buf, sizeof(num_buf), "%d", arith_eval(s));
                value = num_buf;
                while (*s && depth > 0) {
                    if (*s == '(') depth++;
                    else if (*s == ')') depth--;
                    s++;
                }
            } else if (*s == '(') {
                /* $(cmd) -- command substitution: run cmd, insert its output */
                int depth = 1;
                const char *cstart;
                char *ctext;
                int clen;

                s++;			/* past '(' */
                cstart = s;
                while (*s && depth > 0) {
                    if (*s == '(') depth++;
                    else if (*s == ')') { if (--depth == 0) break; }
                    s++;
                }
                clen = s - cstart;
                ctext = arena_alloc(clen + 1);
                memcpy(ctext, cstart, clen);
                ctext[clen] = '\0';
                if (*s == ')') s++;	/* consume ')' */
                value = capture_command(ctext);
            } else if (*s == '#') {
                /* $# -- number of positional parameters */
                snprintf(num_buf, sizeof(num_buf), "%d", pos_nparams);
                value = num_buf;
                s++;
            } else if (*s == '@' || *s == '*') {
                /* $@ / $* -- all positional parameters, space separated */
                int k, f = (quoting == 0) ? 1 : 0;

                for (k = 0; k < pos_nparams; k++) {
                    const char *pp = pos_params[k];

                    if (k > 0) EMITF(' ', f);
                    while (*pp) { EMITF(*pp, f); pp++; }
                }
                s++;
                continue;		/* emitted directly, nothing to append */
            } else if (isdigit((unsigned char)*s)) {
                /* $0 is the shell/function name; $1..$9 are positional */
                int idx = *s - '0';

                s++;
                value = (idx == 0) ? pos_zero
                    : (idx <= pos_nparams ? pos_params[idx - 1] : NULL);
            } else if (*s == '{') {
                /* ${NAME}, ${N}, ${#}, ${@} */
                s++;
                const char *ns = s;
                while (*s && *s != '}')
                    s++;
                namelen = s - ns;
                if (namelen >= MAXVARNAME) namelen = MAXVARNAME - 1;
                memcpy(name_buf, ns, namelen);
                name_buf[namelen] = '\0';
                if (*s == '}') s++;
                if (name_buf[0] == '#') {
                    snprintf(num_buf, sizeof(num_buf), "%d", pos_nparams);
                    value = num_buf;
                } else if (name_buf[0] == '@' || name_buf[0] == '*') {
                    int k, f = (quoting == 0) ? 1 : 0;

                    for (k = 0; k < pos_nparams; k++) {
                        const char *pp = pos_params[k];

                        if (k > 0) EMITF(' ', f);
                        while (*pp) { EMITF(*pp, f); pp++; }
                    }
                    continue;
                } else if (isdigit((unsigned char)name_buf[0])) {
                    int idx = atoi(name_buf);

                    value = (idx == 0) ? pos_zero
                        : (idx <= pos_nparams ? pos_params[idx - 1] : NULL);
                } else {
                    value = get_var(name_buf);
                }
            } else if (isalpha(*s) || *s == '_') {
                /* $NAME */
                const char *ns = s;
                while (isalnum(*s) || *s == '_')
                    s++;
                namelen = s - ns;
                if (namelen >= MAXVARNAME) namelen = MAXVARNAME - 1;
                memcpy(name_buf, ns, namelen);
                name_buf[namelen] = '\0';
                value = get_var(name_buf);
            } else {
                /* bare $ at end or before non-name char -- literal $ */
                EMIT('$');
                continue;
            }

            if (value) {
                int vlen = strlen(value), vi;
                int f = (quoting == 0) ? 1 : 0;

                for (vi = 0; vi < vlen; vi++)
                    EMITF(value[vi], f);
            }
        } else {
            /* ordinary character */
            EMIT(*s);
            s++;
        }
    }

    if (plen == 0) { baselen *= 2; goto restart; } /* ensure room for the nul */
    *p = '\0';
    if (mask)
        mask[p - base] = 0;

#undef NEED
#undef EMITF
#undef EMIT

    if (maskp)
        *maskp = mask;
    return base;
}

/* expand a word to a single joined string (no field splitting) */
static char *
expand_string(const char *s)
{
    return expand_core(s, NULL);
}

/* the current field-splitting set: $IFS, or space/tab/newline by default */
static const char *
cur_ifs(void)
{
    const char *v = get_var("IFS");

    return v != NULL ? v : " \t\n";
}

static int
is_ifs(char c, const char *ifs)
{
    return c != '\0' && strchr(ifs, c) != NULL;
}

/*
 * Expand s and split the result into fields on IFS, appending each to argv.
 * Only bytes from an unquoted expansion may split, so quoted or literal IFS
 * characters stay within a field. A word that expands to nothing yields no
 * field, except one written with quotes ("" and "$empty" still give one empty
 * field). Runs of splittable IFS collapse and bound the fields.
 */
static void
expand_fields(const char *s, char **argv, int *argc, int max)
{
    char *mask, *exp;
    const char *ifs;
    int i = 0, produced = 0;
    int mark = arena_off;	/* expand_core's scratch (exp, mask) starts here */
    int first = *argc;		/* the first field this call appends */

    exp = expand_core(s, &mask);
    ifs = cur_ifs();

    while (exp[i]) {
        int start;

        while (exp[i] && mask[i] && is_ifs(exp[i], ifs))
            i++;			/* skip a run of splittable IFS */
        if (!exp[i])
            break;
        start = i;
        while (exp[i] && !(mask[i] && is_ifs(exp[i], ifs)))
            i++;
        if (*argc < max) {
            int len = i - start;
            char *w = arena_alloc(len + 1);

            memcpy(w, exp + start, len);
            w[len] = '\0';
            argv[(*argc)++] = w;
            produced = 1;
        }
    }

    /* a quoted word that expanded to empty is still one (empty) field */
    if (!produced && exp[0] == '\0' &&
        (strchr(s, '"') != NULL || strchr(s, '\'') != NULL) && *argc < max)
        argv[(*argc)++] = exp;

    /*
     * The field strings are copied out of exp, so expand_core's scratch (the
     * exp and mask buffers, at least 512 bytes a word) is now dead. Shift this
     * call's fields down over it and drop the bump pointer, so a command or a
     * `for` list with many words costs only its field bytes, not the scratch.
     */
    if (*argc == first) {
        arena_off = mark;		/* no field produced: drop all scratch */
    } else if (argv[first] == &arena[mark]) {
        arena_off = mark + 1;		/* the empty field is exp[0]; keep its NUL */
    } else {
        char *wfirst = argv[first];
        int wbytes = arena_off - (int)(wfirst - arena);
        int k;

        memmove(&arena[mark], wfirst, (unsigned)wbytes);
        for (k = first; k < *argc; k++)
            argv[k] = &arena[mark] + (argv[k] - wfirst);
        arena_off = mark + wbytes;
    }
}

/*
 * expand_args - process variable expansion on all arguments
 *
 * updated argv[] in-place. This function won't free() any arguments it replaces.
 *
 * return 0 on success, -1 on failure.
 * return new NULL-terminated argv on success. (allocated from arena)
 * updated argc with new count.
 *
 */
static char **
expand_args(int *argcp, char **argv_in)
{
    int i, argc_in = *argcp, argc = 0;
    char **base, **out;

    /*
     * Expand into a fresh array, leaving the input (the AST node's argv)
     * untouched. A command re-run in a loop body must expand its $vars again
     * each pass, so the template with "$x" cannot be overwritten in place.
     * Each input word may split into several fields on IFS, so size for
     * MAXARGS. base[0] is the spare slot the exec path may fill with /bin/sh.
     */
    base = node_alloc(sizeof(*base) * (MAXARGS + 2));
    out = base + 1;
    base[0] = NULL;
    for (i = 0; i < argc_in && argc < MAXARGS; i++)
        expand_fields(argv_in[i], out, &argc, MAXARGS);
    out[argc] = NULL;
    *argcp = argc;
    return out;
}

/*****************************************************************************
 * Task launcher and job manager
 ****************************************************************************/
static int
lookup_builtin(const char *cmd)
{
    int i;
    for (i = 0; i < (int)(sizeof(builtin_list) / sizeof(*builtin_list)); i++) {
        if (strcmp(builtin_list[i], cmd) == 0) {
            return i;
        }
    }
    /* Functions are not built-ins: execute_tree resolves a defined function
     * (findfunc) after this returns -1, so a function shadows an external
     * command but not a built-in. */
    return -1;
}

static int
try_builtin(char *argv[])
{
    int id = lookup_builtin(argv[0]);
    if (id < 0) return 0; /* not a built-in */

    switch ((enum builtin)id) {
    case B_EXIT: /* built-in command: exit [n] */
        last_status = argv[1] ? atoi(argv[1]) : 0;
        last_line = 1;
        break;
    case B_CD: /* built-in command: cd */
        if (argv[1]) {
            if (port_chdir(argv[1]) < 0) {
                perror(argv[1]);
                last_status = 1;
            }
        } else {
            puts("usage: cd <directory>");
        }
        break;
    case B_BREAK:    /* break [n]: exit the n innermost enclosing loops */
    case B_CONTINUE: /* continue [n]: skip to the next pass of the nth loop */
        if (loop_depth == 0) {
            full_write(STDOUT_FILENO, argv[0], strlen(argv[0]));
            puts(": only meaningful in a loop");
            last_status = 1;
        } else {
            int n = argv[1] ? atoi(argv[1]) : 1;
            if (n < 1)
                n = 1;
            if (n > loop_depth)
                n = loop_depth;
            loop_ctl = (id == B_BREAK) ? LC_BREAK : LC_CONTINUE;
            loop_ctl_count = n;
            last_status = 0;
        }
        break;
    case B_RETURN: /* return [n]: leave the current function with status n */
        if (func_depth == 0) {
            full_write(STDOUT_FILENO, argv[0], strlen(argv[0]));
            puts(": only meaningful in a function");
            last_status = 1;
        } else {
            /* no argument returns the status of the last command run */
            func_return_status = argv[1] ? atoi(argv[1]) : last_status;
            func_return = 1;
            last_status = func_return_status;
        }
        break;
    case B_LOCAL: /* local NAME[=value] ...: declare vars in the function frame */
        if (func_depth == 0) {
            full_write(STDOUT_FILENO, argv[0], strlen(argv[0]));
            puts(": only meaningful in a function");
            last_status = 1;
        } else {
            int i;
            for (i = 1; argv[i]; i++) {
                char *eq = strchr(argv[i], '=');
                if (eq) {
                    *eq = '\0';                     /* split NAME from value */
                    set_local_var(argv[i], eq + 1);
                    *eq = '=';                      /* leave the word intact */
                } else {
                    set_local_var(argv[i], "");     /* declare, shadow, empty */
                }
            }
            last_status = 0;
        }
        break;
#ifdef PORT_HAVE_KILL
    case B_KILL: /* kill HANDLE [status]: terminate a child the shell spawned */
        if (argv[1]) {
            int status = argv[2] ? atoi(argv[2]) : 1;

            if (port_kill((port_handle)atol(argv[1]), status) == 0) {
                last_status = 0;
            } else {
                puts("kill: not supported in this build");
                last_status = 1;
            }
        } else {
            puts("usage: kill handle [status]");
            last_status = 1;
        }
        break;
#endif
    case B_EXPORT: /* export NAME[=value] ...: mark vars for the environment */
        if (argv[1] == NULL) {
            char **env = port_environ();
            int i;

            for (i = 0; env[i]; i++)
                printf("export %s\n", env[i]);
        } else {
            int i;

            for (i = 1; argv[i]; i++) {
                char *eq = strchr(argv[i], '=');

                if (eq) {
                    *eq = '\0';         /* split NAME from value */
                    set_var(argv[i], eq + 1);
                    export_var(argv[i]);
                    *eq = '=';          /* leave the word intact */
                } else {
                    export_var(argv[i]);
                }
            }
        }
        last_status = 0;
        break;
    case B_SET: /* set [--] [arg ...]: replace the positional parameters */
        {
            char **start = argv + 1;
            int count = 0, i;

            if (start[0] != NULL && strcmp(start[0], "--") == 0)
                start++;
            if (start[0] == NULL) {
                /* bare `set` leaves the parameters unchanged; the option and
                 * variable-listing forms are not implemented. */
                last_status = 0;
                break;
            }
            while (start[count] != NULL)
                count++;
            {
                char **arr = malloc((count + 1) * sizeof *arr);

                for (i = 0; i < count; i++)
                    arr[i] = xstrdup(start[i]);
                arr[count] = NULL;
                free_pos_owned();
                pos_owned = arr;
                pos_params = arr;
                pos_nparams = count;
            }
            last_status = 0;
        }
        break;
    case B_TRUE:  /* true, false and : set a status without running a program */
        last_status = 0;
        break;
    case B_FALSE:
        last_status = 1;
        break;
    case B_COLON:
        last_status = 0;
        break;
    }

    return 1;
}

/*****************************************************************************
 * Running a command
 *
 * The process model has one of two shapes, chosen by the plat file and its -D
 * flags. With fork (PORT_HAVE_FORK) a command runs as a forked child that
 * arranges its own descriptors and exec's. Without fork a command is launched
 * with port_spawn, told the three descriptors its child should see.
 ****************************************************************************/

#ifdef PORT_HAVE_FORK
/*
 * spawn - run argv as a child. With forked_flag the caller is already a forked
 * child (a pipeline stage or a subshell), so exec in place and never return on
 * success; otherwise fork first. Returns the child pid, or <0 on fork failure.
 */
static port_handle
spawn(char *argv[], int forked_flag)
{
    port_handle child;

    if (forked_flag) {
        port_child_exec(argv);		/* returns only on failure */
        perror(argv[0]);
        port_child_exit(127);
    }
    child = port_fork();
    if (child < 0) {
        perror("fork()");
    } else if (child == 0) {
        port_child_exec(argv);
        perror(argv[0]);
        port_child_exit(127);
    }
    return child;
}
#endif

/* Collect any finished background jobs without blocking (called at the prompt).
 * A no-op on a platform that does not track background children. */
static void
drain_background(void)
{
    int ws;
    port_handle who;

    while (port_reap_nohang(&ws, &who) > 0)
        ;
}

static void
report_status(port_handle pid, int wstatus)
{
    if (silent_command_count) return;
    if (port_ws_exited(wstatus)) {
        if (port_ws_code(wstatus))
            printf("(process %ld failed with status: %d)\n",
                   (long)pid, port_ws_code(wstatus));
    } else {
        printf("(process %ld exited with signal %d)\n",
               (long)pid, port_ws_termsig(wstatus));
    }
}

static int
update_last_status(port_handle pid, int wstatus)
{
    report_status(pid, wstatus);
    return last_status = port_ws_exited(wstatus)
        ? port_ws_code(wstatus) : 128 + port_ws_termsig(wstatus);
}

#ifdef PORT_SELF_FD_REBIND
static int
redir_default_fd(int rtype)
{
    int default_fd;
    switch (rtype) {
    case T_GREAT:
        default_fd = STDOUT_FILENO;
        break;
    case T_DGREAT:
        default_fd = STDOUT_FILENO;
        break;
    case T_LESS:
        default_fd = STDIN_FILENO;
        break;
    case T_DLESS:
        die("<< not supported");
        return -1;
    default:
        die("unsupported redirection");
        return -1;
    }
    return default_fd;
}
#endif

/*
 * redir_open - open the file for one N_REDIR node. Returns the fd and sets
 * *slot to the descriptor the redirect binds (its explicit fd, or the default
 * for the operator), or -1 on error after a message. The platform's port_open_*
 * hides the open flags and any filesystem quirk such as truncation or append
 * positioning.
 */
static int
redir_open(struct node *n, int *slot)
{
    int fd;

    if (!n->redir.file) {
        puts("no filename");
        return -1;
    }
    switch (n->redir.rtype) {
    case T_GREAT:
        *slot = n->redir.fd < 0 ? STDOUT_FILENO : n->redir.fd;
        fd = port_open_write(n->redir.file, 0);
        break;
    case T_DGREAT:
        *slot = n->redir.fd < 0 ? STDOUT_FILENO : n->redir.fd;
        fd = port_open_write(n->redir.file, 1);
        break;
    case T_LESS:
        *slot = n->redir.fd < 0 ? STDIN_FILENO : n->redir.fd;
        fd = port_open_read(n->redir.file);
        break;
    case T_DLESS:
        die("<< not supported");
        return -1;
    default:
        die("unsupported redirection");
        return -1;
    }
    if (fd < 0) {
        perror(n->redir.file);
        return -1;
    }
    return fd;
}

#ifdef PORT_HAVE_FORK
static int
is_special_builtin(struct node *n)
{
    const char *name;

    while (n && n->type == N_REDIR)
        n = n->redir.cmd;
    if (!n || n->type != N_CMD)
        return 0;
    name = n->cmd.argv[0];
    return lookup_builtin(name) >= 0;
}
#endif

#ifndef PORT_HAVE_FORK
/*
 * Flatten a pipe tree into stages in left-to-right order. The parser may nest
 * pipes either way, so recurse both sides rather than assume a direction.
 * Returns the new stage count. Used only by the spawn model's pipeline.
 */
static int
collect_pipe_stages(struct node *n, struct node **stages, int max, int ns)
{
    if (n == NULL)
        return ns;
    if (n->type == N_PIPE) {
        ns = collect_pipe_stages(n->pipe.left, stages, max, ns);
        ns = collect_pipe_stages(n->pipe.right, stages, max, ns);
        return ns;
    }
    if (ns < max)
        stages[ns++] = n;
    return ns;
}
#endif

#ifdef PORT_SELF_FD_REBIND
/*
 * Apply one redirect to the shell's own descriptors: open the file and bind it
 * onto the target with dup2. The caller saves and restores the target around
 * this, since it mutates the shell's fds. Used by the fork model (in a forked
 * child, or around a builtin) and by a no-fork platform whose spawned children
 * inherit the shell's descriptors.
 */
static int
do_redir(struct node *n)
{
    int slot, fd = redir_open(n, &slot);

    if (fd < 0)
        return -1;
    if (fd != slot) {
        if (port_dup2(fd, slot) < 0) {
            perror(n->redir.file);
            port_close(fd);
            return -1;
        }
        port_close(fd);
    }
    return 0;
}
#endif

#ifndef PORT_HAVE_FORK
/*
 * Spawn model. Walk a command's N_REDIR chain, opening each target into the fd
 * triple port_spawn will give the child (slot k <- the opened fd, over any pipe
 * end a caller preset). The opened fds are recorded so the caller closes them
 * after the spawn. Returns the inner N_CMD, or NULL on a failed redirect or a
 * non-simple command.
 */
static struct node *
apply_redirs_to_fds(struct node *n, int fds[3], int *openfds, int *nopen)
{
    while (n != NULL && n->type == N_REDIR) {
        int slot, f = redir_open(n, &slot);

        if (f < 0)
            return NULL;
        if (slot < 0 || slot > 2) {
            puts("jsh: redirect fd out of range");
            port_close(f);
            return NULL;
        }
        fds[slot] = f;
        openfds[(*nopen)++] = f;
        n = n->redir.cmd;
    }
    if (n == NULL || n->type != N_CMD) {
        if (n != NULL)
            puts("jsh: pipeline stage must be a simple command");
        return NULL;
    }
    return n;
}

/*
 * Spawn one pipeline stage. base carries the stdin/stdout the surrounding pipes
 * assign (or -1 for the shell's own); a stage-local redirect layers on top and
 * wins. Returns the child handle, or 0.
 */
static port_handle
spawn_stage(struct node *stage, const int base[3])
{
    int fds[3], openfds[3], nopen = 0, i, eargc;
    struct node *cmd;
    char **eargv;
    port_handle h;

    fds[0] = base[0];
    fds[1] = base[1];
    fds[2] = base[2];
    cmd = apply_redirs_to_fds(stage, fds, openfds, &nopen);
    if (cmd == NULL) {
        for (i = 0; i < nopen; i++)
            port_close(openfds[i]);
        return 0;
    }
    eargc = cmd->cmd.argc;
    eargv = expand_args(&eargc, cmd->cmd.argv);
    h = port_spawn(eargv, fds);
    for (i = 0; i < nopen; i++)
        port_close(openfds[i]);
    return h;
}
#endif

/*
 * glob_match - shell pattern match for case patterns.
 *
 * Supports '*' (any run), '?' (one char), and '[...]' sets with ranges and a
 * leading '!' or '^' negation. Anything else matches literally. Returns 1 on
 * a full match of str.
 */
static int
glob_match(const char *pat, const char *str)
{
    while (*pat) {
        if (*pat == '*') {
            pat++;
            if (*pat == '\0')
                return 1;		/* trailing '*' matches the rest */
            while (*str) {
                if (glob_match(pat, str))
                    return 1;
                str++;
            }
            return glob_match(pat, str);	/* try the empty tail */
        } else if (*pat == '?') {
            if (*str == '\0')
                return 0;
            pat++;
            str++;
        } else if (*pat == '[') {
            const char *p = pat + 1;
            int neg = 0, matched = 0;

            if (*p == '!' || *p == '^') {
                neg = 1;
                p++;
            }
            while (*p && *p != ']') {
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    if ((unsigned char)*str >= (unsigned char)p[0] &&
                        (unsigned char)*str <= (unsigned char)p[2])
                        matched = 1;
                    p += 3;
                } else {
                    if (*str == *p)
                        matched = 1;
                    p++;
                }
            }
            if (*p == ']')
                p++;
            if (*str == '\0' || matched == neg)
                return 0;
            pat = p;
            str++;
        } else {
            if (*pat != *str)
                return 0;
            pat++;
            str++;
        }
    }
    return *str == '\0';
}

/*
 * At an enclosing loop, act on a pending break/continue. Returns nonzero if
 * this loop should stop iterating: a break aimed here, or any control aimed at
 * an outer loop (this loop stops and the signal is left set, its count
 * decremented, for the outer loop to see). Returns zero to keep iterating: no
 * signal pending, or a continue aimed at this loop (the signal is cleared).
 */
static int
loop_ctl_stop(void)
{
    int ctl;

    if (loop_ctl == LC_NONE)
        return 0;
    if (loop_ctl_count > 1) {
        loop_ctl_count--;	/* aimed at an outer loop: stop, keep the signal */
        return 1;
    }
    ctl = loop_ctl;
    loop_ctl = LC_NONE;
    loop_ctl_count = 0;
    return ctl == LC_BREAK;
}

/*
 * execute_tree - walks the AST, processing elements.
 *
 * forked_flag is set if we have fork()'d inside an N_REDIR, this prevents the
 * chained N_REDIR or N_CMD from doing an additional fork().
 *
 * return 0 on success, non-zero on error.
 * 127 is an internal error for the shell.
 *
 */
static int
execute_tree(struct node *n, int forked_flag)
{
#ifdef PORT_HAVE_FORK
    int pfd[2];
    int wstatus2;
    port_handle pid2;
#endif
    int wstatus;
    port_handle child;
    int rc, body_rc;
    int i;
    struct func *f;

    if (!n) return 0; /* do nothing on an empty tree */

    switch (n->type) {
    case N_CMD: {
        /*
         * A pending & runs this command in the background. Consume the flag at
         * the leaf so it applies only to this command and never leaks into a
         * function body or a re-run loop iteration. Only external commands are
         * backgrounded; a builtin or a function runs in the foreground.
         */
        int bg = bg_pending;
        bg_pending = 0;
        /*
         * Expand into a local argv, leaving the node's template intact so a
         * command re-run in a loop body re-expands its $vars each pass.
         */
        int eargc = n->cmd.argc;
        char **eargv = expand_args(&eargc, n->cmd.argv);

        /* try built-in commands: exit, cd, ... A builtin reports its outcome
         * in last_status (0 success), which if/while/&& read, so propagate it
         * rather than a flat success. */
        if (try_builtin(eargv))
            return last_status;
        /*
         * A defined function shadows an external command of the same name. Run
         * its body as an ordinary list (forked_flag 0): the body is not a single
         * leaf that may exec in place, and if we are already in a forked context
         * (a pipe or subshell child) it still needs each command to fork.
         */
        if (eargv[0] && (f = findfunc(eargv[0])) != NULL) {
            /* run the body with the call's arguments as $1..$n, $0 the name */
            char **save_p = pos_params;
            int save_n = pos_nparams;
            char *save_0 = pos_zero;
            char **save_owned = pos_owned;
            int save_depth = loop_depth;
            int rc;

            pos_zero = eargv[0];
            pos_params = eargv + 1;
            pos_nparams = eargc - 1;
            pos_owned = NULL;	/* the call owns no set-storage of its own yet */
            /* a loop in the body is its own scope; break/continue must not
             * escape into a loop the caller is running */
            loop_depth = 0;
            func_depth++;
            /* a fresh frame holds this call's "local" variables; popping it
             * on return drops them and unshadows the caller's variables */
            push_local_var_frame();
            rc = execute_tree(f->body, 0);
            pop_local_var_frame();
            /* return unwinds to here and sets the function's exit status */
            if (func_return) {
                rc = func_return_status;
                func_return = 0;
            }
            func_depth--;
            loop_ctl = LC_NONE;
            loop_ctl_count = 0;
            loop_depth = save_depth;
            free_pos_owned();	/* drop any params a `set` in the body installed */
            pos_owned = save_owned;
            pos_params = save_p;
            pos_nparams = save_n;
            pos_zero = save_0;
            return last_status = rc;
        }
#ifdef PORT_HAVE_FORK
        child = spawn(eargv, forked_flag);
        if (child > 0) {
            if (bg) {
                announce_bg(child);
                return last_status = 0;
            }
            if (port_waitpid(child, &wstatus) < 0) {
                perror("waitpid()");
                return 0;
            }
            update_last_status(child, wstatus);
            return last_status;
        }
        return 127;
#else
        /*
         * No fork: launch the command with its three descriptors unchanged
         * (the shell's own), and wait. A serial platform cannot truly run a
         * job in the background, so it ignores the trailing & and waits here.
         */
        (void)forked_flag;
        {
            int fds[3] = { -1, -1, -1 };

            child = port_spawn(eargv, fds);
            if (child <= 0)
                return 127;
#ifdef PORT_SERIAL
            (void)bg;	/* no background on a serial platform */
#else
            if (bg) {
                announce_bg(child);
                return last_status = 0;
            }
#endif
            port_wait(child, &wstatus);
            update_last_status(child, wstatus);
            return last_status;
        }
#endif
    }

    case N_LIST:
        last_status = execute_tree(n->list.left, forked_flag);
        /* a pending break/continue/return skips the rest of the list */
        if (loop_ctl || func_return)
            return last_status;
        /* short-circuit && and ||, the fall-through case is for ; and if the
         * &&/|| is not short circuited */
        if (n->list.op == T_AND && last_status != 0)
            return last_status;
        if (n->list.op == T_OR && last_status == 0)
            return last_status;
        return last_status = execute_tree(n->list.right, forked_flag);

    case N_ASSIGN:
        /*
         * Set the variable (value expanded now), then run the command the
         * assignments prefix, if any. Without env passing to spawn, prefixed
         * assignments set shell variables rather than only for the command; a
         * bare assignment (cmd NULL) just sets the variable. The write lands
         * in a matching "local" frame if one exists, else the global frame.
         */
        set_var(n->assign.var, expand_string(n->assign.value));
        if (n->assign.cmd != NULL)
            return last_status = execute_tree(n->assign.cmd, forked_flag);
        return last_status = 0;

    case N_PIPE:
#ifdef PORT_HAVE_FORK
        /* create a pipe, fork a child for each side wired to it, then wait */
        if (port_pipe(pfd) == -1) {
            perror("pipe()");
            return 127;
        }
        child = port_fork();
        if (child == 0) {
            port_close(pfd[0]);
            port_dup2(pfd[1], STDOUT_FILENO);
            port_close(pfd[1]);
            execute_tree(n->pipe.left, 1);
            port_child_exit(last_status);
        } else if (child < 0) {
            perror("fork()");
        }
        pid2 = port_fork();
        if (pid2 == 0) {
            port_close(pfd[1]);
            port_dup2(pfd[0], STDIN_FILENO);
            port_close(pfd[0]);
            execute_tree(n->pipe.right, 1);
            port_child_exit(last_status);
        } else if (pid2 < 0) {
            perror("fork()");
        }
        port_close(pfd[0]);
        port_close(pfd[1]);
        port_waitpid(child, &wstatus);
        report_status(child, wstatus);
        port_waitpid(pid2, &wstatus2);
        return update_last_status(pid2, wstatus2);
#elif defined(PORT_SERIAL)
        /*
         * No fork and no concurrency: run the stages one at a time, each
         * stage's stdout captured to a temporary file the next stage reads as
         * its stdin. The last stage writes to the shell's own stdout. The
         * exit status is the last stage's.
         */
        {
            struct node *stages[16];
            char cur[JSH_TMPMAX], prev[JSH_TMPMAX];
            int ns, k, have_prev = 0, st = 0;

            ns = collect_pipe_stages(n, stages, 16, 0);
            for (k = 0; k < ns; k++) {
                int base[3] = { -1, -1, -1 };
                int infd = -1, outfd = -1;
                port_handle h;

                if (have_prev) {
                    infd = port_open_read(prev);
                    if (infd < 0) { perror(prev); break; }
                    base[0] = infd;
                }
                if (k < ns - 1) {
                    if (!port_tmpname(cur, sizeof cur)) {
                        if (infd >= 0) port_close(infd);
                        break;
                    }
                    outfd = port_open_write(cur, 0);
                    if (outfd < 0) {
                        perror(cur);
                        if (infd >= 0) port_close(infd);
                        break;
                    }
                    base[1] = outfd;
                }
                h = spawn_stage(stages[k], base);
                if (infd >= 0) port_close(infd);
                if (outfd >= 0) port_close(outfd);
                if (have_prev) port_remove(prev);
                if (h > 0) {
                    port_wait(h, &wstatus);
                    st = port_ws_code(wstatus);
                }
                if (k < ns - 1) {
                    memcpy(prev, cur, sizeof prev);
                    have_prev = 1;
                } else {
                    have_prev = 0;
                }
            }
            if (have_prev)
                port_remove(prev);
            return last_status = st;
        }
#else
        /*
         * No fork: flatten the pipe chain and spawn one child per stage, each
         * bound to the surrounding pipe ends. The shell holds every pipe fd and
         * closes its own copy as soon as the stage that uses it is spawned, so a
         * writer child's exit closes the write end and the reader sees EOF.
         * Each stage must reduce to a simple command.
         */
        {
            struct node *stages[16];
            port_handle handles[16];
            int ns, k, nh = 0, rfd = -1, pe[2];

            ns = collect_pipe_stages(n, stages, 16, 0);
            for (k = 0; k < ns; k++) {
                int base[3] = { -1, -1, -1 };
                int wr = -1;
                port_handle h;

                if (rfd >= 0)
                    base[0] = rfd;
                if (k < ns - 1) {
                    if (port_pipe(pe) != 0) {
                        perror("pipe()");
                        break;
                    }
                    wr = pe[1];
                    base[1] = wr;
                }
                h = spawn_stage(stages[k], base);
                if (rfd >= 0)
                    port_close(rfd);
                if (wr >= 0)
                    port_close(wr);
                if (h > 0 && nh < 16)
                    handles[nh++] = h;
                rfd = (k < ns - 1) ? pe[0] : -1;
            }
            if (rfd >= 0)
                port_close(rfd);

            wstatus = 0;
            for (k = 0; k < nh; k++)
                port_wait(handles[k], &wstatus);
            return last_status = port_ws_code(wstatus);
        }
#endif

    case N_IF:
        last_status = 0;
        silent_command_count++; /* hide if's cond command */
        rc = execute_tree(n->if_.cond, forked_flag);
        silent_command_count--;
        if (rc == 0) {
            return execute_tree(n->if_.then_body, forked_flag);
        } else {
            return execute_tree(n->if_.else_body, forked_flag);
        }

    case N_REDIR:
#ifdef PORT_HAVE_FORK
        if (!forked_flag && is_special_builtin(n)) {
            /* a builtin runs in the shell: save the fd, redirect, run, restore */
            int target = n->redir.fd < 0 ?
                redir_default_fd(n->redir.rtype) : n->redir.fd;
            int saved = port_dup(target);

            if (do_redir(n)) return 127;
            rc = execute_tree(n->redir.cmd, 0);
            port_dup2(saved, target);
            port_close(saved);
            return rc;
        }
        /* external command: fork, redirect in the child, and exec */
        if (!forked_flag) {
            child = port_fork();
            if (child < 0)
                die_p("fork()");
            if (!child) {
                if (do_redir(n)) port_child_exit(127);
                port_child_exit(execute_tree(n->redir.cmd, 1));
            }
            port_waitpid(child, &wstatus);
            return update_last_status(child, wstatus);
        }
        if (do_redir(n)) port_child_exit(127);
        return execute_tree(n->redir.cmd, 1);
#elif defined(PORT_SELF_FD_REBIND)
        /*
         * No fork, but the shell can rebind its own fds and a spawned child
         * inherits them. Apply the redirect to the shell around running the
         * inner command, then restore. A builtin or function runs with it, and
         * an external command spawned inside inherits the redirected fd.
         */
        {
            int target = n->redir.fd < 0 ?
                redir_default_fd(n->redir.rtype) : n->redir.fd;
            int saved = port_dup(target);

            (void)forked_flag;
            if (do_redir(n)) {
                if (saved >= 0) {
                    port_dup2(saved, target);
                    port_close(saved);
                }
                return last_status = 127;
            }
            rc = execute_tree(n->redir.cmd, 0);
            if (saved >= 0) {
                port_dup2(saved, target);
                port_close(saved);
            } else {
                port_close(target);
            }
            return last_status = rc;
        }
#else
        /*
         * No fork and no fd inheritance: a child's descriptors come only from
         * the map passed to port_spawn. Collect the redirect chain into that
         * map and spawn the inner command. A redirect wraps only a simple
         * command. A builtin or function runs in the shell and cannot have its
         * in-process output redirected, so run it unredirected rather than
         * truncate the target as a side effect.
         */
        {
            struct node *inner = n;
            int fds[3] = { -1, -1, -1 };
            int openfds[3], nopen = 0, i;
            struct node *cmd;
            char **eargv;
            int eargc;
            port_handle h;

            (void)forked_flag;
            while (inner != NULL && inner->type == N_REDIR)
                inner = inner->redir.cmd;
            if (inner == NULL || inner->type != N_CMD) {
                puts("jsh: redirection only on a simple command");
                return last_status = 127;
            }
            if (inner->cmd.argv[0] != NULL &&
                (lookup_builtin(inner->cmd.argv[0]) >= 0 ||
                 findfunc(inner->cmd.argv[0]) != NULL))
                return last_status = execute_tree(inner, 0);

            cmd = apply_redirs_to_fds(n, fds, openfds, &nopen);
            if (cmd == NULL) {
                for (i = 0; i < nopen; i++)
                    port_close(openfds[i]);
                return last_status = 127;
            }
            eargc = cmd->cmd.argc;
            eargv = expand_args(&eargc, cmd->cmd.argv);
            h = port_spawn(eargv, fds);
            for (i = 0; i < nopen; i++)
                port_close(openfds[i]);
            if (h <= 0)
                return last_status = 127;
            port_wait(h, &wstatus);
            update_last_status(h, wstatus);
            return last_status;
        }
#endif

    case N_SUBSHELL:
#ifdef PORT_HAVE_FORK
        child = port_fork();
        if (child < 0) {
            perror("fork()");
            return 127;
        }
        if (!child)
            /*
             * The fork above is the subshell's isolation; the body is a whole
             * list, so run it normally (forked_flag 0) and let each command
             * fork as usual. Passing 1 here would make the first command exec
             * in place and replace the subshell, so the rest never ran.
             */
            port_child_exit(execute_tree(n->subshell.body, 0));
        port_waitpid(child, &wstatus);
        return update_last_status(child, wstatus);
#else
        /*
         * No fork means no isolation: run the body in this same process. A cd
         * or variable change inside the subshell leaks to the parent. This is
         * the accepted degrade on a platform without fork.
         */
        (void)forked_flag;
        return last_status = execute_tree(n->subshell.body, 0);
#endif

    case N_WHILE: {
        /*
         * The condition and body re-expand their words every pass, each
         * expansion landing in the arena above where the loop began. Reset the
         * bump pointer to that mark each pass so a loop runs any number of
         * times in bounded memory. The parse tree sits below the mark and is
         * untouched; values that must outlive a pass (variables) are copied
         * into their own storage, not left in the arena.
         */
        int mark = arena_off;

        body_rc = 0;
        loop_depth++;
        while (1) {
            arena_off = mark;
            silent_command_count++;
            rc = execute_tree(n->while_.cond, forked_flag);
            silent_command_count--;
            if (n->while_.negate ? !rc : rc) break;
            body_rc = execute_tree(n->while_.body, forked_flag);
            if (func_return) break;
            if (loop_ctl_stop()) break;
        }
        arena_off = mark;
        loop_depth--;
        return last_status = body_rc;
    }

    case N_FOR: {
        /*
         * The 'in' words are expanded and split on IFS into the iteration
         * list. With no 'in', iterate the positional parameters, as
         * "for x in $@" does.
         */
        char *fwords[MAXARGS];
        int fn = 0;

        if (n->for_.words) {
            for (i = 0; i < n->for_.nwords && fn < MAXARGS; i++)
                expand_fields(n->for_.words[i], fwords, &fn, MAXARGS);
        } else {
            for (i = 0; i < pos_nparams && fn < MAXARGS; i++)
                fwords[fn++] = pos_params[i];
        }

        body_rc = 0;
        loop_depth++;
        push_local_var_frame();
        {
            /*
             * fwords was expanded above and sits below this mark, so it stays
             * live; resetting to the mark after each pass reclaims only the
             * body's expansions, keeping a long loop in bounded memory. The
             * loop variable is copied into the frame, not held in the arena.
             */
            int mark = arena_off;

            for (i = 0; i < fn; i++) {
                set_local_var(n->for_.var, fwords[i]);
                body_rc = execute_tree(n->for_.body, forked_flag);
                arena_off = mark;
                if (func_return) break;
                if (loop_ctl_stop()) break;
            }
        }
        pop_local_var_frame();
        loop_depth--;
        return last_status = body_rc;
    }

    case N_CASE: {
        /*
         * Expand the subject word, then the first clause with a matching
         * pattern runs and the statement stops. Patterns are expanded too, so
         * a $var in a pattern works; glob metacharacters come from the literal.
         */
        char *w = expand_string(n->case_.word);
        struct node_case_item *it;
        int i;

        for (it = n->case_.items; it != NULL; it = it->next)
            for (i = 0; it->patterns[i] != NULL; i++)
                if (glob_match(expand_string(it->patterns[i]), w))
                    return last_status = execute_tree(it->body, forked_flag);
        return last_status = 0;		/* no clause matched */
    }

    case N_BACK:
        /*
         * Run the wrapped command in the background. With no fork only a simple
         * command can be detached, so set bg_pending for the N_CMD leaf to spawn
         * without waiting. A pipe or compound construct cannot be backgrounded,
         * so it runs in the foreground; the & then only means "return 0 once it
         * has been started". Either way the shell does not wait, so the status
         * of a backgrounded command is 0.
         */
        if (n->back.cmd && n->back.cmd->type == N_CMD)
            bg_pending = 1;
        execute_tree(n->back.cmd, forked_flag);
        bg_pending = 0;
        return last_status = 0;

    default:
        die("not supported");
    }

    /* we should not get here */
    abort();
    return last_status;	/* unreachable; some compilers want a return here */
}
