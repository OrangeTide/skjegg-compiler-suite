/* jsh.c - Jon's Shell */
/* Copyright (c) 2026 Jon Mayo - MIT-0 OR Public Domain */
/* Introduction
 * ============
 *
 * A subset of the POSIX shell for tiny systems. Beyond the V7 Bourne shell it
 * adds functions with local variables, $(( )) arithmetic and the $( ) command
 * substitution syntax (no V7 backticks); it keeps the V7 control structures,
 * && / || lists, until, pipelines and here-documents, and omits [[ ]], arrays
 * and job control. Command-line globbing (*, ?, [...]) is done where the
 * platform sets PORT_HAVE_GLOB.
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
 * for_cmd      = 'for' NAME ('in' word*)? (';' | '\n') 'do' list 'done'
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
 * Integer-only expression evaluator, recursive descent over C long (so the
 * range is at least 32 bits on every platform, not the 16 of a 16-bit int).
 * The shell lexer sees $(( as a single token and scans for the
 * matching )) by tracking paren depth (start at 2, ( increments,
 * ) decrements, done at 0). The inner string is handed to the
 * arithmetic evaluator as an opaque expression. Bare identifiers
 * are implicitly treated as $NAME variable references.
 *
 * Operator precedence (high to low):
 *   unary - +
 *   * / %
 *   + -
 *   < <= > >=
 *   == !=
 *   = += -= *= /= %=  (assignment, right-associative)
 * An assignment stores into the named variable (local if one is in scope,
 * else global) and yields the stored value. Division or modulo by zero
 * yields 0.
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
 * - Built-ins: cd, pwd, export, unset, set, true, false, :, break, continue,
 *   return, local, which, type, hash, command, getopts, shift, read, printf,
 *   echo, test (and its [ spelling), alias, unalias, path, eval, . (dot), exec
 *   (and kill where the platform supports it)
 * - export NAME[=value] to pass a variable to child processes
 * - Comments (# to end of line) in command position
 * - && / || short-circuit lists
 * - Here-documents (<<WORD)
 * - Subshells ( list )
 * - Brace groups { list; }
 * - Command substitution $(cmd)
 * - Arithmetic expansion $((expr))
 * - Pathname globbing (*, ? and [...] in a word's last component, where the
 *   platform sets PORT_HAVE_GLOB)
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
 * The reader works one line at a time, but a compound command may span several
 * lines. The parser counts the compounds it has opened (open_blocks); while
 * that count is positive and the lexer reaches the end of the current line, it
 * pulls the next line and appends it after a '\n' separator, so "for", "while",
 * "if", "case", a group or a funcdef body can be written across lines. The
 * whole compound must still fit in one linebuf (MAXLINE bytes). A trailing
 * backslash is a line continuation too: the lexer pulls the next line in over
 * the backslash, joining the two with nothing between them.
 *
 * Bugs
 * ----
 *
 * [ ] A quoted string must open and close on one line. A newline or a trailing
 *     backslash inside "..." or '...' is not a line continuation, so a string
 *     cannot span lines. An unquoted trailing backslash still continues.
 *
 * [ ] Syntax errors in function definitions can leak memory.
 * [ ] The hash cache stores a resolved path only up to HASHPATH (256) bytes and
 *     skips a longer one, which then resolves afresh every time rather than
 *     caching. The cap keeps the cache a small fixed array for tiny targets.
 * [ ] A here-document (<<WORD) inside $(...) is not collected: the body would
 *     have to come from the surrounding input, which the captured text has
 *     already passed. Use a here-document at the top level instead.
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
 * [x] built-ins: cd, pwd, export, unset, set, which, type, hash, command,
 *     getopts, shift, read, printf, echo, test/[, alias, unalias, path, eval,
 *     . (dot), exec, break, continue, return, local, true, false and : are
 *     done; kill is a built-in only where the platform defines PORT_HAVE_KILL,
 *     otherwise it resolves as an external command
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
#define JSH_VERSION "1.7.0"	/* @version */

#include "port.h"

/*****************************************************************************
 * Macros
 ****************************************************************************/

/*
 * Size tuning. These caps set the fixed statics that make up almost all of the
 * bss: the node arena, the alias table and the hash cache (see the bss caution
 * in PORTING.md). Each can be overridden from the build with -D, so a limited
 * target can shrink the data segment to fit a small window; defining JSH_SMALL
 * selects a compact profile in one flag, and a -D on any single cap still wins
 * over it. Shrinking a cap only narrows a limit (line length, alias count,
 * cached path length); within those limits the shell behaves the same.
 */
#ifdef JSH_SMALL
# ifndef ARENA_SIZE
#  define ARENA_SIZE 8192
# endif
# ifndef MAXLINE
#  define MAXLINE 1024
# endif
# ifndef MAXALIAS
#  define MAXALIAS 16
# endif
# ifndef ALIAS_VAL_MAX
#  define ALIAS_VAL_MAX 96
# endif
# ifndef NHASH
#  define NHASH 8
# endif
# ifndef HASHPATH
#  define HASHPATH 64
# endif
#endif

#ifndef ARENA_SIZE
#define ARENA_SIZE 16384
#endif
#ifndef MAXVARNAME
#define MAXVARNAME 32
#endif
#ifndef MAXLINE
#define MAXLINE 2048
#endif
#ifndef MAXARGS
#define MAXARGS  64
#endif
#ifndef READ_BLOCK
#define READ_BLOCK 512   /* reader's read-ahead block for seekable input */
#endif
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
    char *file;     /* target file name; for T_DLESS the body is in heredoc */
    char *heredoc;  /* here-document body (T_DLESS only), else NULL */
    int heredoc_expand; /* expand $ in the body (unquoted delimiter) */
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
    B_PWD,
    B_BREAK,
    B_CONTINUE,
    B_RETURN,
    B_LOCAL,
    B_EXPORT,
    B_UNSET,
    B_WHICH,
    B_TYPE,
    B_HASH,
    B_COMMAND,
    B_GETOPTS,
    B_SHIFT,
    B_READ,
    B_PRINTF,
    B_ECHO,
    B_TEST,
    B_BRACKET,
    B_ALIAS,
    B_UNALIAS,
    B_PATH,
#ifdef PORT_HAVE_KILL
    B_KILL,
#endif
    B_SET,
    B_EVAL,
    B_DOT,
    B_EXEC,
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
    char exported;      /* marked for the environment of spawned commands */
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
static void show_prompt(const char *var, const char *dflt);
static int xgetline(unsigned start);
static void input_presync(void);
static void input_postsync(void);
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
static void do_exec(char **argv);
static int execute_tree(struct node *n, int forked_flag);
static void set_pwd(const char *target);
static void import_environ(void);
static void hash_clear(void);
static struct var_frame var_frame_global, *var_frame_head = &var_frame_global;

/*****************************************************************************
 * Globals
 ****************************************************************************/

#ifdef PORT_HAS_RAW_TTY
static char crlf[3] = "\r\n";	/* the raw reader ends a line with CR LF */
#endif
static const char * const prompt = "$ ";      /* default PS1, the main prompt */
static const char * const cont_prompt = "> "; /* default PS2, while a line continues */
static const char * const builtin_list[] = {
    [B_EXIT] = "exit", [B_CD] = "cd", [B_PWD] = "pwd",
    [B_BREAK] = "break", [B_CONTINUE] = "continue",
    [B_RETURN] = "return", [B_LOCAL] = "local",
    [B_EXPORT] = "export",
    [B_UNSET] = "unset",
    [B_WHICH] = "which",
    [B_TYPE] = "type",
    [B_HASH] = "hash",
    [B_COMMAND] = "command",
    [B_GETOPTS] = "getopts",
    [B_SHIFT] = "shift",
    [B_READ] = "read",
    [B_PRINTF] = "printf",
    [B_ECHO] = "echo",
    [B_TEST] = "test",
    [B_BRACKET] = "[",
    [B_ALIAS] = "alias",
    [B_UNALIAS] = "unalias",
    [B_PATH] = "path",
#ifdef PORT_HAVE_KILL
    [B_KILL] = "kill",
#endif
    [B_SET] = "set",
    [B_EVAL] = "eval", [B_DOT] = ".", [B_EXEC] = "exec",
    [B_TRUE] = "true", [B_FALSE] = "false", [B_COLON] = ":",
};
/*
 * Aliases: a fixed table of name -> replacement text, persistent across input
 * lines (not arena-allocated). A command whose first word names an alias has
 * that word replaced by the alias text, split on whitespace, before the command
 * runs. The text is not re-quoted, so an alias holds a simple word list;
 * `alias ll='ls -l'` works, embedded quotes in the value do not.
 */
/* Overridable; see the size-tuning block near the top of the file. */
#ifndef MAXALIAS
#define MAXALIAS      64
#endif
#ifndef ALIAS_NAME_MAX
#define ALIAS_NAME_MAX 32
#endif
#ifndef ALIAS_VAL_MAX
#define ALIAS_VAL_MAX 256
#endif
struct alias {
    char name[ALIAS_NAME_MAX];
    char value[ALIAS_VAL_MAX];
};
static struct alias aliases[MAXALIAS];
static int nalias;

static char linebuf[MAXLINE];
static unsigned linebuf_len;
static int  input_fd = STDIN_FILENO; /* fd the reader pulls script text from */
static const char *input_str; /* non-NULL: read the script from this string (-c) */
static unsigned input_str_pos;/* next byte of input_str the reader will take */
static int open_blocks;	/* compound blocks whose closer is not yet parsed; while
                         * positive the reader pulls continuation lines */
static int lex_from_string; /* parsing a string in place (eval, .): never pull
                             * continuation lines from the outer input */
static int last_line; /* xgetline() has seen an EOF, or user has typed "exit" */
static int terminal_mode; /* true if standard input is an interactive terminal */
static struct token cur_tok;    /* current token */
static struct token peek_tok;   /* look-ahead token */
static int have_peek; /* is peek_tok valid? */
static char *lexpos; /* current position in linebuf for lexer */
static int in_funcdef; /* set/clear when entering/leaving funcdef. this changes the allocation between arena and malloc/calloc. */
static struct func *func_head;
static int last_status; /* holds most recent exit status from execute_tree */

/*
 * Builtin output goes through jout, which is normally stdout. While the shell
 * captures the output of a $(...) body or sends a builtin's output to a file,
 * it points jout at the stream port_cap_begin returns. On a platform with dup2
 * that stream is stdout itself (fd 1 is rebound onto the capture, so a command
 * the body spawns is captured too); on one without dup2 (WASI) it is a memory
 * stream or file the builtin writes to directly. Either way the shell needs no
 * descriptor juggling of its own.
 */
static FILE *jout;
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
    jout = stdout;	/* builtin output stream; retargeted only during capture */

    const char *scriptfile = NULL;
    int ai = 1;			/* first argv index not yet given a role */
    int force_interactive = 0;	/* -i: prompt even when input is not a tty */

    if (argc > 0)
        pos_zero = argv[0];	/* $0 default: the shell's own name */

    /*
     * Invocation forms:
     *   jsh                 read standard input (a REPL on a terminal)
     *   jsh -c CMD [N [A..]] run the string CMD; N becomes $0, A.. the $1..
     *   jsh -s [args...]     read standard input; args become $1..
     *   jsh -i [args...]     read standard input as a REPL, prompts forced on
     *   jsh FILE [args...]   run the script FILE; args become $1..
     *   jsh --version        print the version and exit
     * The first operand that is not an option is a script file. Arguments after
     * the script or after -c/-s become the positional parameters.
     */
    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        puts("jsh " JSH_VERSION);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "-c") == 0) {
        if (argc < 3) {
            fprintf(stderr, "jsh: -c requires an argument\n");
            return 2;
        }
        input_str = argv[2];		/* run this string, then exit */
        ai = 3;
        if (ai < argc)			/* the operand after CMD, if any, is $0 */
            pos_zero = argv[ai++];
    } else if (argc > 1 && (strcmp(argv[1], "-s") == 0 ||
                            strcmp(argv[1], "-") == 0)) {
        ai = 2;				/* read standard input; args are $1.. */
    } else if (argc > 1 && strcmp(argv[1], "-i") == 0) {
        force_interactive = 1;		/* prompt even on a non-terminal stdin */
        ai = 2;				/* read standard input; args are $1.. */
    } else if (argc > 1 && argv[1][0] == '-') {
        fprintf(stderr, "jsh: unknown option %s\n", argv[1]);
        return 2;
    } else if (argc > 1) {
        scriptfile = argv[1];		/* a script file to run */
        pos_zero = argv[1];		/* $0 is the script name */
        ai = 2;
    }
    pos_params = argv + ai;
    pos_nparams = argc - ai;

    port_init();
    if (scriptfile) {
        input_fd = port_open_read(scriptfile);
        if (input_fd < 0) {
            perror(scriptfile);
            return 127;
        }
    }
    /*
     * Interactive when the script comes from standard input and that is a
     * terminal, or when -i forces it on a non-terminal stdin. A -c string or a
     * named file is never interactive. Interactive mode writes the prompts; the
     * raw-tty reader still enters raw mode and echoes only on a real terminal.
     */
    terminal_mode = (input_str == NULL && scriptfile == NULL) &&
                    (force_interactive || port_isatty());
    atexit(port_term_restore);
    import_environ();	/* make $HOME, $PATH and the rest visible to expansion */
    set_pwd(NULL);	/* seed $PWD from the directory the shell starts in */

    while (!last_line) {
        drain_background();	/* collect finished background jobs */
        /*
         * Prompt only when input is interactive, so a script from a pipe or a
         * file gets none, and its captured output stays clean. port_isatty
         * reports this: a real terminal on a raw-tty platform, and the cooked
         * console on a platform whose host does the line editing.
         */
        if (terminal_mode)
            show_prompt("PS1", prompt);
        if (xgetline(0) < 0) {
            break;
        }
        if (linebuf_len) {
            lexpos = linebuf;
            have_peek = 0;
            struct node *tree = p_program();
            input_presync();
            execute_tree(tree, 0);
            input_postsync();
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

/*
 * Block buffering for a script read from a seekable regular file. Both readers
 * share it: the reader pulls input a block at a time (rbuf) instead of a byte
 * at a time. That lets the reader run ahead of the command line it is on and
 * would swallow input an external command is meant to inherit, so the main loop
 * brackets each command with input_presync and input_postsync: the first puts
 * the file offset back at the first byte not yet consumed, the second notices
 * whether a child moved the offset and either keeps the read-ahead or drops it.
 * When standard input cannot seek (a pipe or a tty) input_buffered stays 0 and
 * the reader keeps to one byte at a time, which leaves whatever follows the
 * current line in the stream for a child to read.
 */
static char rbuf[READ_BLOCK]; /* read-ahead buffer, used only when buffering */
static int  rbuf_len;         /* bytes currently held in rbuf */
static int  rbuf_pos;         /* next unconsumed byte in rbuf */
static long rbuf_end;         /* file offset one past rbuf[rbuf_len - 1] */
static int  input_buffered;   /* the script source is a seekable regular file */

/* Decide once whether standard input can seek, and turn on buffering if so. */
static void
input_probe(void)
{
    static int probed;
    long pos;

    if (probed)
        return;
    probed = 1;
    pos = port_lseek(input_fd, 0, PORT_SEEK_CUR);
    if (pos >= 0) {
        input_buffered = 1;
        rbuf_end = pos;  /* the buffer is empty, so this is the live offset */
    }
}

/* Refill rbuf from the current file offset. Returns the byte count, 0 at EOF. */
static int
rbuf_fill(void)
{
    int n = (int)port_read(input_fd, rbuf, READ_BLOCK);

    if (n < 0)
        die_p("read");
    rbuf_pos = 0;
    rbuf_len = n;
    rbuf_end += n;
    return n;
}

/*
 * Assemble one line from the read-ahead buffer. Both readers call it once
 * input_buffered is set; it never echoes, so it suits the raw reader's
 * non-interactive (redirected-file) case as well as the cooked reader. Returns
 * the line length, or -1 at EOF with nothing pending. A line longer than
 * MAXLINE aborts with "overflow!", as the raw and cooked byte readers do.
 * Reading begins at linebuf[start], so a continuation line appends to what is
 * already there; start is 0 for a fresh line.
 */
static int
xgetline_buffered(unsigned start)
{
    unsigned len = start;
    char c;

    for (;;) {
        if (rbuf_pos == rbuf_len && rbuf_fill() == 0) { /* EOF */
            last_line = 1;
            if (len == start)
                return -1;
            break;
        }
        c = rbuf[rbuf_pos++];
        if (c == '\n' || c == '\r')
            break;
        if (c == '\b' || c == 127) {	/* editing fallback */
            if (len > 0)
                len--;
            continue;
        }
        if (len >= MAXLINE - 1)
            die("overflow!");
        linebuf[len++] = c;
    }
    linebuf[len] = '\0';
    linebuf_len = len;
    return (int)len;
}

/*
 * Before a command line runs, position standard input at the first byte the
 * reader has not consumed, so an external command that inherits the descriptor
 * reads from there rather than past the read-ahead. A no-op without buffering,
 * and when the buffer is empty the offset already sits at that byte.
 */
static void
input_presync(void)
{
    /* The handoff only matters when a child inherits the same descriptor the
     * reader reads from, i.e. when the script is standard input. A named script
     * file or a -c string is read separately and never handed to a child. */
    if (input_fd != STDIN_FILENO)
        return;
    if (input_buffered && rbuf_pos < rbuf_len)
        port_lseek(STDIN_FILENO, rbuf_end - (rbuf_len - rbuf_pos),
                   PORT_SEEK_SET);
}

/*
 * After a command line has run, resync the reader with standard input. If the
 * offset is still where input_presync left it, no child read the descriptor, so
 * restore the read-ahead offset and keep the buffer. If a child moved it, the
 * buffered bytes are stale: drop them and continue from where the child left
 * off. When the buffer was already empty, just record the live offset.
 */
static void
input_postsync(void)
{
    long cur, logical;

    if (!input_buffered || input_fd != STDIN_FILENO)
        return;
    cur = port_lseek(STDIN_FILENO, 0, PORT_SEEK_CUR);
    if (cur < 0)
        return;
    if (rbuf_pos == rbuf_len) {
        rbuf_end = cur;
        return;
    }
    logical = rbuf_end - (rbuf_len - rbuf_pos);
    if (cur == logical)
        port_lseek(STDIN_FILENO, rbuf_end, PORT_SEEK_SET);
    else {
        rbuf_pos = rbuf_len = 0;
        rbuf_end = cur;
    }
}

/*
 * String reader for -c: hand the next line of input_str to the parser, the same
 * way the fd readers hand over a line. Reading begins at linebuf[start] so a
 * continuation line appends. Returns the line length, or -1 at the end of the
 * string with nothing pending. A line longer than MAXLINE aborts with
 * "overflow!", as the other readers do.
 */
static int
xgetline_str(unsigned start)
{
    unsigned len = start;
    char c;

    for (;;) {
        c = input_str[input_str_pos];
        if (c == '\0') {		/* end of the -c string */
            last_line = 1;
            if (len == start) {
                linebuf[len] = '\0';
                linebuf_len = len;
                return -1;
            }
            break;			/* a final line without a newline */
        }
        input_str_pos++;
        if (c == '\n')
            break;
        if (c == '\r')
            continue;
        if (len >= MAXLINE - 1)
            die("overflow!");
        linebuf[len++] = c;
    }
    linebuf[len] = '\0';
    linebuf_len = len;
    return (int)len;
}

#ifdef PORT_HAS_RAW_TTY
/*
 * Raw-tty reader: the console has no line editing of its own, so jsh puts it in
 * raw mode (port_term_raw), echoes each byte as it arrives, and handles
 * backspace itself. Returns the line length, or <0 at EOF with nothing typed.
 * A script redirected from a seekable file is not interactive, so it takes the
 * buffered path instead and never enters raw mode.
 */
static int
xgetline(unsigned start)
{
    unsigned len;
    int e;
    char c;
    char *p = linebuf + start;

    if (input_str)
        return xgetline_str(start);
    input_probe();
    if (input_buffered)
        return xgetline_buffered(start);

    /*
     * Raw mode and the echo belong to a real terminal we own, not to the -i
     * flag: with -i on a pipe there is nothing to put in raw mode and the host
     * supplies no echo to suppress, so key those on port_isatty, not on
     * terminal_mode (which here only decides whether a prompt was written).
     */
    int tty = port_isatty();

    if (tty)
        port_term_raw();
    for (len = start; len < MAXLINE; ) {
        e = (int)port_read(input_fd, &c, 1);
        if (e < 0) die_p("read");
        if (e == 0 || c == '\n' || c == '\r') { /* end on EOF, CR, or LF */
            if (e == 0) last_line = 1;
            if (tty)
                full_write(STDOUT_FILENO, crlf, 2);
            linebuf_len = len;
            *p = 0;
            port_term_restore();
            return (e == 0 && len == start) ? -1 : (int)len;
        }
        if (c == '\b' || c == 127) { /* Backspace/Delete */
            if (len > 0) {
                len--;
                p--;
                if (tty)
                    full_write(STDOUT_FILENO, "\b \b", 3); /* destructive erase */
            }
            continue;
        }
        if (tty)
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
 * A script from a seekable file takes the buffered path above instead.
 */
static int
xgetline(unsigned start)
{
    unsigned len = start;
    int e;
    char c;

    if (input_str)
        return xgetline_str(start);
    input_probe();
    if (input_buffered)
        return xgetline_buffered(start);

    for (;;) {
        e = (int)port_read(input_fd, &c, 1);
        if (e < 0)
            die_p("read");
        if (e == 0) {			/* EOF */
            last_line = 1;
            if (len == start)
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
        if (len >= MAXLINE - 1)
            die("overflow!");
        linebuf[len++] = c;
    }
    linebuf[len] = '\0';
    linebuf_len = len;
    return (int)len;
}
#endif

/*
 * Pull one more line while a compound command is still open, appending it to
 * linebuf after a '\n' separator so the lexer reads it as the next statement.
 * The lexer calls this when it reaches the end of linebuf with open_blocks set.
 * Returns 0 on success, or -1 when no more input follows (EOF) or linebuf is
 * full, in which case linebuf is left as it was and the caller yields T_EOF so
 * the parser reports the unterminated compound. A whole multi-line compound
 * must therefore fit in one linebuf (MAXLINE bytes).
 */
static int
read_continuation(void)
{
    unsigned base = linebuf_len;

    if (lex_from_string)
        return -1;		/* a string in place is all the input there is */
    if (last_line)
        return -1;		/* input is already exhausted */
    if (base + 1 >= MAXLINE)
        return -1;		/* no room to append another line */
    if (terminal_mode)
        show_prompt("PS2", cont_prompt);
    linebuf[base] = '\n';	/* the lexer reads this as a statement separator */
    if (xgetline(base + 1) < 0) {
        linebuf[base] = '\0';	/* nothing followed: undo the separator */
        linebuf_len = base;
        return -1;
    }
    return 0;
}

/*
 * A backslash at the very end of the line is a line continuation. The reader
 * stripped the newline, so the backslash sits at the end of linebuf; pull the
 * next line in over it, joining the two lines with nothing between, so
 * "echo one\<newline>two" reads as "echo onetwo". The lexer calls this when a
 * word scan meets a trailing backslash (the next byte is the terminator). On
 * success lexpos still points at the join, now the first byte of the pulled
 * line. Returns -1 when no more input follows (EOF, or a string lexed in
 * place), leaving the backslash in linebuf for the caller to take literally.
 */
static int
read_bs_continuation(void)
{
    unsigned base = (unsigned)(lexpos - linebuf);	/* the backslash is here */

    if (lex_from_string)
        return -1;		/* a string in place is all the input there is */
    if (last_line)
        return -1;		/* input is already exhausted */
    linebuf[base] = '\0';	/* drop the backslash */
    linebuf_len = base;
    if (terminal_mode)
        show_prompt("PS2", cont_prompt);
    if (xgetline(base) < 0) {
        linebuf[base] = '\\';	/* nothing followed: put the backslash back */
        linebuf[base + 1] = '\0';
        linebuf_len = base + 1;
        return -1;
    }
    return 0;
}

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

    open_blocks = 0;	/* a fresh line starts with no compound open */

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
     * A body may open with one or more newlines, as when "do" or "then" ends a
     * line and the first command follows on the next. Skip them so the list
     * starts at the first real token.
     */
    while (peek_token() == T_NEWLINE)
        next_token();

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

/* Growing scratch buffer for assembling a here-document body. */
static char *hd_buf;
static int hd_cap;
static int hd_len;

static void
hd_append(const char *s, int n)
{
    if (hd_len + n + 1 > hd_cap) {
        while (hd_len + n + 1 > hd_cap)
            hd_cap = hd_cap ? hd_cap * 2 : 256;
        hd_buf = realloc(hd_buf, hd_cap);
        if (hd_buf == NULL)
            die("out of memory");
    }
    memcpy(hd_buf + hd_len, s, n);
    hd_len += n;
}

/*
 * collect_heredoc - read a here-document body at parse time and return it as an
 * owned string (arena, or malloc inside a funcdef, like the rest of the tree).
 * The body runs from the line after the operator up to a line equal to delim;
 * with strip set (the <<- form) leading tabs are dropped from each body line
 * and from the delimiter line. Reading happens here, as the command is parsed,
 * so the body lines are consumed before they would be read as commands.
 *
 * Two sources: normal input is read a line at a time with xgetline, and the
 * unparsed remainder of the current line is saved and restored around the
 * reads so the rest of the line (a pipe, a following command) still parses.
 * When parsing a string in place (eval and the dot command set lex_from_string)
 * the body is scanned from the string and spliced out so the remainder follows
 * the delimiter line.
 */
static char *
collect_heredoc(const char *delim, int strip)
{
    char *body;
    int dlen = (int)strlen(delim);

    hd_len = 0;

    if (lex_from_string) {
        char *line_end = strchr(lexpos, '\n');

        if (line_end != NULL) {
            char *scan = line_end + 1, *afterdelim = NULL;

            while (*scan) {
                char *nl = strchr(scan, '\n');
                int linelen = nl ? (int)(nl - scan) : (int)strlen(scan);
                int skip = 0;

                if (strip)
                    while (skip < linelen && scan[skip] == '\t')
                        skip++;
                if (linelen - skip == dlen &&
                    strncmp(scan + skip, delim, dlen) == 0) {
                    afterdelim = nl ? nl + 1 : scan + linelen;
                    break;
                }
                hd_append(scan + skip, linelen - skip);
                hd_append("\n", 1);
                if (!nl) {
                    scan += linelen;
                    break;
                }
                scan = nl + 1;
            }
            if (afterdelim == NULL) {
                fprintf(stderr, "jsh: here-document delimited by end of "
                        "input (wanted %s)\n", delim);
                afterdelim = scan;
            }
            /* splice the body out: the rest follows the current line's end */
            memmove(line_end + 1, afterdelim, strlen(afterdelim) + 1);
        }
    } else {
        char *remainder = xstrdup(lexpos);

        for (;;) {
            const char *l;
            int skip = 0;

            if (terminal_mode)
                show_prompt("PS2", cont_prompt);
            if (xgetline(0) < 0) {
                fprintf(stderr, "jsh: here-document delimited by end of "
                        "file (wanted %s)\n", delim);
                break;
            }
            l = linebuf;
            if (strip)
                while (l[skip] == '\t')
                    skip++;
            if ((int)(linebuf_len) - skip == dlen &&
                strcmp(l + skip, delim) == 0)
                break;
            hd_append(l + skip, (int)linebuf_len - skip);
            hd_append("\n", 1);
        }
        strcpy(linebuf, remainder);
        linebuf_len = (unsigned)strlen(remainder);
        lexpos = linebuf;
        have_peek = 0;
        free(remainder);
    }

    body = node_alloc(hd_len + 1);
    if (hd_len)
        memcpy(body, hd_buf, hd_len);
    body[hd_len] = '\0';
    return body;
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
            redir->heredoc = NULL;
            redir->heredoc_expand = 0;
            redir->cmd = head;

            if (tok == T_DLESS) {
                /*
                 * A here-document: the word is the delimiter. A leading '-'
                 * (the <<- form) strips leading tabs from the body. A quote or
                 * backslash in the delimiter makes the body literal; strip
                 * those quoting characters to get the delimiter text. Then read
                 * the body from the input now.
                 */
                char *d = cur_tok.str, *r, *w;
                int strip = 0;

                redir->heredoc_expand = 1;
                if (d[0] == '-') {
                    strip = 1;
                    d++;
                }
                for (r = w = d; *r; r++) {
                    if (*r == '\'' || *r == '"' || *r == '\\') {
                        redir->heredoc_expand = 0;
                        continue;
                    }
                    *w++ = *r;
                }
                *w = '\0';
                redir->heredoc = collect_heredoc(d, strip);
            }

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
        open_blocks++;		/* the body may span lines until '}' */
        in_funcdef = 1;
        newfunc(first, p_list());
        in_funcdef = 0;
        open_blocks--;
        expect(T_RBRACE, 0);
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
    struct node *n;

    if (tok != T_IF && tok != T_WHILE && tok != T_UNTIL && tok != T_FOR
        && tok != T_CASE && tok != T_LBRACE && tok != T_LPAREN)
        return NULL;

    /*
     * A compound stays open until its closing keyword, so while it is being
     * parsed the reader pulls continuation lines: a for, while, if, case,
     * group or subshell may span several input lines.
     */
    open_blocks++;
    if (tok == T_IF) { n = p_if_cmd(); }
    else if (tok == T_WHILE || tok == T_UNTIL) { n = p_while_cmd(); }
    else if (tok == T_FOR) { n = p_for_cmd(); }
    else if (tok == T_CASE) { n = p_case_cmd(); }
    else if (tok == T_LBRACE) {
        next_token();
        n = p_list();
        expect(T_RBRACE, 0);
    } else { /* T_LPAREN */
        next_token();
        n = node_alloc(sizeof(struct node_subshell));
        n->type = N_SUBSHELL;
        n->subshell.body = p_list();
        expect(T_RPAREN, 0);
    }
    open_blocks--;
    return n;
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

    while ((tok = peek_token()) == T_SEMI || tok == T_NEWLINE)
        next_token();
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

    /* A trailing backslash at a token boundary is a line continuation: pull the
     * next line in over it and rescan, so the join leaves no empty word. If no
     * line follows, fall through and the backslash begins a word of its own. */
    if (*lexpos == '\\' && lexpos[1] == '\0' && read_bs_continuation() == 0)
        return lex_one(tok);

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
        if (open_blocks > 0 && read_continuation() == 0)
            return lex_one(tok);	/* pulled more input; rescan from here */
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
        } else if (*lexpos == '\\' && lexpos[1] == '\0') {
            /* trailing backslash: a line continuation, so pull the next line
             * in over it and rescan from the join. If none follows, keep it. */
            if (read_bs_continuation() != 0)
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
    v->exported = 0;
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
            /* replace cur with newvar, keeping the export mark: once a name is
             * exported, a later assignment to it stays exported (POSIX). */
            newvar->exported = cur->exported;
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
 * del_var - remove the innermost binding of a variable.
 *
 * unset drops the name in the current scope: a local shadowing a global is
 * removed, revealing the global, the way a shell scopes unset. Returns 1 if a
 * binding was removed.
 */
static int
del_var(const char *var)
{
    struct var_frame *frame;

    for (frame = var_frame_head; frame; frame = frame->next) {
        struct var **last = &frame->head, *cur;

        while ((cur = *last)) {
            const char *name;

            extract_var(cur, &name, NULL);
            if (strcmp(name, var) == 0) {
                *last = cur->next;
                cur->next = NULL;
                free_var(cur);
                return 1;
            }
            last = &cur->next;
        }
    }
    return 0;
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
 * show_prompt - write an interactive prompt: the value of shell variable var
 * (PS1 for the main prompt, PS2 for a continued line) if it is set, otherwise
 * the built-in default. The value is used literally, with no expansion, so a
 * prompt holds a fixed string rather than, say, the current directory. The
 * prompt goes to standard error, as an interactive shell's does, so a
 * redirected or captured standard output stays free of it.
 */
static void
show_prompt(const char *var, const char *dflt)
{
    const char *p = get_var(var);

    if (p == NULL)
        p = dflt;
    /*
     * Flush pending builtin output first. Builtins write to jout (buffered),
     * while this prompt and command output go straight to a descriptor; without
     * the flush a prompt could overtake output that is still in jout's buffer,
     * which matters when standard output and standard error share a stream.
     */
    fflush(jout);
    full_write(STDERR_FILENO, p, strlen(p));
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
    /* An exported name keeps its mark across the assignment (see
     * _set_frame_var), so build_env picks up the new value: export is sticky,
     * not a one-time copy. */
    /* A new PATH invalidates every remembered lookup. */
    if (strcmp(var, "PATH") == 0)
        hash_clear();
}

/*
 * export_var - mark a name for the environment of spawned commands.
 *
 * The name is set up in the nearest frame that holds it, or created empty in
 * the global frame, and flagged exported. build_env later projects every
 * exported name, at its current value, into the environment a child receives,
 * so the shell carries its own environment rather than the host's.
 */
static void
export_var(const char *name)
{
    struct var_frame *frame = find_var_frame(name);
    struct var *v;

    if (frame == NULL) {
        _set_frame_var(name, "", &var_frame_global);
        frame = &var_frame_global;
    }
    for (v = frame->head; v; v = v->next) {
        const char *nm;

        extract_var(v, &nm, NULL);
        if (strcmp(nm, name) == 0) {
            v->exported = 1;
            return;
        }
    }
}

/*
 * build_env - the environment a spawned child receives: every exported name at
 * its current value, the innermost binding winning a shadow. Returns a malloc'd
 * NULL-terminated array of malloc'd "NAME=VALUE" strings; free_env frees it.
 * The shell owns this, so export reaches a child even where the platform has no
 * setenv of its own.
 */
static char **
build_env(void)
{
    struct var_frame *f;
    struct var *v;
    int cap = 8, n = 0;
    char **env = malloc(cap * sizeof *env);

    for (f = var_frame_head; f; f = f->next) {
        for (v = f->head; v; v = v->next) {
            const char *name, *val;
            char *entry;
            size_t nl, vl;
            int i, dup = 0;

            if (!v->exported)
                continue;
            extract_var(v, &name, NULL);
            nl = strlen(name);
            for (i = 0; i < n; i++)	/* a nearer frame already emitted it */
                if (strncmp(env[i], name, nl) == 0 && env[i][nl] == '=') {
                    dup = 1;
                    break;
                }
            if (dup)
                continue;
            /* Use the effective value, so a non-exported local shadowing an
             * exported outer name still exports the value in scope. */
            val = get_var(name);
            if (n + 1 >= cap) {
                cap *= 2;
                env = realloc(env, cap * sizeof *env);
            }
            vl = strlen(val);
            entry = malloc(nl + 1 + vl + 1);
            memcpy(entry, name, nl);
            entry[nl] = '=';
            memcpy(entry + nl + 1, val, vl + 1);
            env[n++] = entry;
        }
    }
    env[n] = NULL;
    return env;
}

static void
free_env(char **env)
{
    char **p;

    for (p = env; *p; p++)
        free(*p);
    free(env);
}

/*
 * normalize_path - resolve "." and ".." textually in an absolute path.
 *
 * A logical normalization: it collapses repeated slashes, drops ".", and pops a
 * component for "..", all without touching the filesystem, so a symlink in the
 * path is preserved rather than resolved. in must be absolute; the result is
 * written to buf (cap bytes) and is "/" when everything cancels out.
 */
static void
normalize_path(const char *in, char *buf, int cap)
{
    const char *p = in;
    int len = 0;
    int stack[64], sp = 0;	/* buf offset of each kept component's '/' */

    while (*p) {
        const char *seg;
        int seglen;

        while (*p == '/')
            p++;
        if (*p == '\0')
            break;
        seg = p;
        while (*p && *p != '/')
            p++;
        seglen = (int)(p - seg);
        if (seglen == 1 && seg[0] == '.')
            continue;
        if (seglen == 2 && seg[0] == '.' && seg[1] == '.') {
            if (sp > 0)
                len = stack[--sp];	/* pop the last component */
            continue;
        }
        if (sp < (int)(sizeof stack / sizeof stack[0]) &&
            len + 1 + seglen < cap) {
            stack[sp++] = len;
            buf[len++] = '/';
            memcpy(buf + len, seg, (size_t)seglen);
            len += seglen;
        }
    }
    if (len == 0)
        buf[len++] = '/';
    buf[len] = '\0';
}

/*
 * set_pwd - track a logical working directory in PWD, exported so a child
 * inherits it. A logical PWD keeps the path the user walked, symlinks and all,
 * rather than the system's resolved path.
 *
 * With a target (after cd) PWD is the target resolved against the current PWD
 * and normalized, so "cd ." and "cd foo/.." keep the name the user sees. With
 * no target (at startup) an absolute inherited PWD is trusted, else the system
 * is asked through port_getcwd. A platform that can neither report the
 * directory nor inherit a PWD leaves it unset.
 */
static void
set_pwd(const char *target)
{
    char cur[MAXLINE], joined[MAXLINE], norm[MAXLINE];
    const char *base;

    if (target == NULL) {
        base = get_var("PWD");
        if (base != NULL && base[0] == '/') {
            normalize_path(base, norm, sizeof norm);
            set_var("PWD", norm);
            export_var("PWD");
            return;
        }
        if (port_getcwd(cur, sizeof cur) == NULL)
            return;
        set_var("PWD", cur);
        export_var("PWD");
        return;
    }
    if (target[0] == '/') {
        normalize_path(target, norm, sizeof norm);
    } else {
        base = get_var("PWD");
        if (base == NULL || base[0] != '/') {
            /* no logical base to extend: ask the system instead */
            if (port_getcwd(cur, sizeof cur) == NULL)
                return;
            set_var("PWD", cur);
            export_var("PWD");
            return;
        }
        snprintf(joined, sizeof joined, "%s/%s", base, target);
        normalize_path(joined, norm, sizeof norm);
    }
    set_var("PWD", norm);
    export_var("PWD");
}

/*
 * import_environ - make the inherited environment visible as shell variables.
 *
 * Expansion reads shell variables with get_var, not the environment, so a name
 * the shell started with ($HOME, $PATH) would otherwise expand to nothing. Copy
 * each NAME=VALUE the platform hands back into the global frame and mark it
 * exported, since an inherited name passes on to the shell's own children.
 * Called once at startup, before $PWD is seeded.
 */
static void
import_environ(void)
{
    char **env = port_environ();
    int i;

    for (i = 0; env[i]; i++) {
        const char *eq = strchr(env[i], '=');
        char name[MAXVARNAME];
        int n;

        if (eq == NULL)
            continue;
        n = (int)(eq - env[i]);
        if (n <= 0 || n >= MAXVARNAME)
            continue;
        memcpy(name, env[i], n);
        name[n] = '\0';
        _set_frame_var(name, eq + 1, &var_frame_global);
        export_var(name);
    }
}

/*****************************************************************************
 * Arithmetic evaluation for $(( expr ))
 *
 * A small recursive-descent evaluator over C long, so the range is the same at
 * least 32 bits on every platform (and not the 16 bits a 16-bit int would give
 * on real-mode DOS). Precedence, high to low: unary +/-, * / %, binary + -,
 * relational < <= > >=, equality == !=, assignment = += -= *= /= %= (lowest,
 * right-associative). A bare identifier is a variable reference (its value
 * read with get_var and parsed as a long, 0 if unset); an identifier on the
 * left of an assignment operator is the target, set with set_var.
 * Division or modulo by zero yields 0.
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

static long arith_assign(void);

static long
arith_primary(void)
{
    long v;

    arith_skip();
    if (*arith_p == '(') {
        arith_p++;
        v = arith_assign();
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
        return val ? atol(val) : 0;
    }
    return 0;
}

static long
arith_mul(void)
{
    long v = arith_primary(), d;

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

static long
arith_add(void)
{
    long v = arith_mul();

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

static long
arith_rel(void)
{
    long v = arith_add();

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

static long
arith_expr(void)
{
    long v = arith_rel();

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

/*
 * arith_assign - the lowest precedence level: assignment to a variable.
 *
 * An assignment is a bare identifier followed by one of = += -= *= /= %=.
 * It is right-associative, so a = b = 3 sets both to 3, and the result is
 * the value stored. The name is set in whatever frame already holds it (a
 * local stays local), or created in the global frame, matching set_var's
 * scope rules for an ordinary assignment. Anything that is not an lvalue
 * assignment falls through to a plain expression, so the identifier scan is
 * rewound before arith_expr runs.
 */
static long
arith_assign(void)
{
    const char *save;
    char name[MAXVARNAME];
    int i = 0;
    long rhs, cur;
    char op = 0;

    arith_skip();
    save = arith_p;
    if (isalpha((unsigned char)*arith_p) || *arith_p == '_') {
        while ((isalnum((unsigned char)*arith_p) || *arith_p == '_')
               && i < MAXVARNAME - 1)
            name[i++] = *arith_p++;
        name[i] = '\0';
        arith_skip();
        if (*arith_p == '=' && arith_p[1] != '=') {
            op = '=';
            arith_p++;
        } else if ((*arith_p == '+' || *arith_p == '-' || *arith_p == '*' ||
                    *arith_p == '/' || *arith_p == '%') && arith_p[1] == '=') {
            op = *arith_p;
            arith_p += 2;
        }
        if (op != 0) {
            char buf[24];
            const char *val;

            rhs = arith_assign();
            if (op == '=') {
                cur = rhs;
            } else {
                val = get_var(name);
                cur = val ? atol(val) : 0;
                switch (op) {
                case '+': cur += rhs; break;
                case '-': cur -= rhs; break;
                case '*': cur *= rhs; break;
                case '/': cur = rhs ? cur / rhs : 0; break;
                case '%': cur = rhs ? cur % rhs : 0; break;
                }
            }
            snprintf(buf, sizeof(buf), "%ld", cur);
            set_var(name, buf);
            return cur;
        }
    }
    arith_p = save;
    return arith_expr();
}

static long
arith_eval(const char *expr)
{
    arith_p = expr;
    return arith_assign();
}

/*****************************************************************************
 * Command substitution $(command)
 ****************************************************************************/
#define CMDSUB_MAX 4096

/*
 * Run shell text and capture its stdout, for $(command). The text is parsed
 * into a tree (the lexer no longer mutates its input, so it can scan this
 * string directly), then run with the shell's standard output sent to a capture
 * the port provides (see port_cap_begin). The output is capped at CMDSUB_MAX
 * bytes with trailing newlines stripped, as command substitution requires.
 */
static char *
capture_command(const char *text)
{
    char *save_lexpos = lexpos;
    struct token save_cur = cur_tok, save_peek = peek_tok;
    int save_have = have_peek;
    struct node *tree;
    FILE *cap, *save;
    char *out, *buf = NULL;
    int total = 0, n;

    /* parse the substitution text with a saved/restored lexer state */
    lexpos = (char *)text;
    have_peek = 0;
    tree = p_list();
    lexpos = save_lexpos;
    cur_tok = save_cur;
    peek_tok = save_peek;
    have_peek = save_have;

    /* Flush pending builtin output to the real stdout before the capture rebinds
     * fd 1 (or swaps jout), so earlier output cannot leak into this body's. */
    fflush(jout);

    /*
     * Run the body in the shell's own process (so it sees the shell's functions
     * and variables) with its output sent to a capture buffer the port provides.
     * port_cap_begin hides the mechanism: it rebinds fd 1 onto a temporary file
     * where the platform has dup2 (so a command the body spawns is captured too),
     * swaps the jout stream for a memory stream where it has no dup2 (WASI), or
     * routes both the shell's output and a spawned child's output to one sink on
     * an fd-map model (skjegg). jsh needs no per-platform code here.
     *
     * The result buffer is taken from the arena only after the body has run and
     * is sized to the captured bytes, not reserved at CMDSUB_MAX up front: a
     * nested $(...) would otherwise hold one full-size buffer per level and
     * overflow a small arena (as on the 16-bit DOS build).
     */
    cap = port_cap_begin(NULL, 0);
    if (cap != NULL) {
        save = jout;
        jout = cap;
        execute_tree(tree, 0);
        fflush(jout);		/* push the body's builtin output to the capture */
        jout = save;
        n = port_cap_end(cap, &buf);
        if (buf != NULL) {
            total = n < CMDSUB_MAX - 1 ? n : CMDSUB_MAX - 1;
            while (total > 0 && buf[total - 1] == '\n')
                total--;		/* strip trailing newlines */
        }
    }

    out = arena_alloc(total + 1);
    if (total > 0)
        memcpy(out, buf, (size_t)total);
    out[total] = '\0';
    free(buf);			/* free(NULL) is harmless when nothing was captured */
    return out;
}

/*
 * Per-byte expansion mask bits, recorded alongside each expanded byte for the
 * callers that split and glob. A byte may carry either, both, or neither.
 */
#define M_SPLIT 1	/* from an unquoted expansion, so it may split on IFS */
#define M_GLOB  2	/* unquoted, so a *, ? or [ here is a glob metacharacter */

#ifdef PORT_HAVE_GLOB
/*
 * Command-line globbing. jsh expands *, ? and [...] in the last path component
 * of a word against the filesystem; any leading directory component is used
 * literally. A metacharacter counts only where its mask byte has M_GLOB, so a
 * quoted or backslash-escaped *, ? or [ stays literal. A pattern that matches
 * nothing is left unchanged, as POSIX directs.
 */

/* Is there an active glob metacharacter in field[0..len)? */
static int
has_glob(const char *field, const char *fmask, int len)
{
    int k;

    for (k = 0; k < len; k++)
        if ((fmask[k] & M_GLOB) &&
            (field[k] == '*' || field[k] == '?' || field[k] == '['))
            return 1;
    return 0;
}

/*
 * Match the NUL-terminated name against the pattern pat[0..plen), where pat[k]
 * is a metacharacter only when pmask[k] has M_GLOB. A recursive matcher, like
 * glob_match, but length-bounded and mask-aware.
 */
static int
glob1(const char *pat, const char *pmask, int plen, const char *str)
{
    int pi = 0;

    while (pi < plen) {
        char c = pat[pi];
        int meta = (pmask[pi] & M_GLOB);

        if (meta && c == '*') {
            if (++pi == plen)
                return 1;		/* trailing '*' matches the rest */
            for (;;) {
                if (glob1(pat + pi, pmask + pi, plen - pi, str))
                    return 1;
                if (*str == '\0')
                    return 0;
                str++;
            }
        } else if (meta && c == '?') {
            if (*str == '\0')
                return 0;
            pi++;
            str++;
        } else if (meta && c == '[') {
            int j = pi + 1, neg = 0, matched = 0;

            if (j < plen && (pat[j] == '!' || pat[j] == '^')) {
                neg = 1;
                j++;
            }
            while (j < plen && pat[j] != ']') {
                if (j + 2 < plen && pat[j + 1] == '-' && pat[j + 2] != ']') {
                    if ((unsigned char)*str >= (unsigned char)pat[j] &&
                        (unsigned char)*str <= (unsigned char)pat[j + 2])
                        matched = 1;
                    j += 3;
                } else {
                    if (*str == pat[j])
                        matched = 1;
                    j++;
                }
            }
            if (j < plen && pat[j] == ']')
                j++;
            if (*str == '\0' || matched == neg)
                return 0;
            pi = j;
            str++;
        } else {
            if (*str != c)
                return 0;
            pi++;
            str++;
        }
    }
    return *str == '\0';
}

static int
glob_cmp(const void *a, const void *b)
{
    return strcmp(*(const char * const *)a, *(const char * const *)b);
}

/*
 * Expand the field field[0..len) (with its mask fmask) against the filesystem,
 * appending each matching path to argv. Returns the number of fields appended,
 * or 0 when the field has no active metacharacter in its last component or when
 * nothing matches, in which case the caller emits the literal field.
 */
static int
glob_expand(const char *field, const char *fmask, int len,
            char **argv, int *argc, int max)
{
    char dir[MAXLINE];
    const char *pat, *pmask, *name;
    int slash = -1, k, plen, prefixlen, first, added = 0, dl;
    port_dir *d;

    if (!has_glob(field, fmask, len))
        return 0;
    for (k = 0; k < len; k++)
        if (field[k] == '/')
            slash = k;
    prefixlen = slash + 1;			/* through the last '/', or 0 */
    pat = field + prefixlen;
    pmask = fmask + prefixlen;
    plen = len - prefixlen;
    if (!has_glob(pat, pmask, plen))
        return 0;				/* metachar only in a dir prefix */

    if (prefixlen == 0) {
        dir[0] = '.';
        dir[1] = '\0';
    } else if (prefixlen == 1) {
        dir[0] = '/';				/* "/pat": the root directory */
        dir[1] = '\0';
    } else {
        dl = prefixlen - 1;			/* drop the trailing '/' */
        if (dl >= MAXLINE)
            dl = MAXLINE - 1;
        memcpy(dir, field, dl);
        dir[dl] = '\0';
    }

    d = port_opendir(dir);
    if (d == NULL)
        return 0;				/* unreadable: leave it literal */

    first = *argc;
    while ((name = port_readdir(d)) != NULL && *argc < max) {
        int nl;
        char *w;

        /* A leading dot matches only an explicit dot in the pattern, and "."
         * and ".." are never produced by a wildcard. */
        if (name[0] == '.' && !(plen > 0 && pat[0] == '.'))
            continue;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (!glob1(pat, pmask, plen, name))
            continue;
        nl = (int)strlen(name);
        w = arena_alloc(prefixlen + nl + 1);
        memcpy(w, field, prefixlen);
        memcpy(w + prefixlen, name, nl);
        w[prefixlen + nl] = '\0';
        argv[(*argc)++] = w;
        added++;
    }
    port_closedir(d);

    if (added > 1)
        qsort(argv + first, added, sizeof *argv, glob_cmp);
    return added;
}
#endif /* PORT_HAVE_GLOB */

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
expand_core(const char *start, char **maskp, int heredoc)
{
    unsigned baselen = 256, plen;
    char *base, *mask, *p;
    const char *s;
    unsigned quoting; /* 0 = no quote, 1 = single quote, 2 = double quote */
    char name_buf[MAXVARNAME];
    char num_buf[24]; /* fits a 64-bit long from arithmetic, "%ld" */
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
     * EMITF records, alongside each byte, the M_SPLIT and M_GLOB bits (see
     * above): M_SPLIT on bytes from an unquoted expansion, so they split on
     * IFS; M_GLOB on unquoted bytes, so a *, ? or [ there is a glob
     * metacharacter. Quoted and escaped bytes carry neither. A caller that
     * needs neither passes maskp NULL.
     */
#define NEED(n) do { if (plen <= (unsigned)(n)) { baselen *= 2; goto restart; } } while(0)
#define EMITF(c, f) do { NEED(1); if (mask) mask[p - base] = (f); *p++ = (c); plen--; } while(0)
#define EMIT(c) EMITF((c), 0)

    while (*s) {
        /*
         * In here-document mode quotes are literal and only $ (and a backslash
         * before $, backtick or backslash) is special, so skip the quote
         * toggles and the general backslash escape and let those bytes fall
         * through to the literal copy at the end.
         */
        if (*s == '\'' && quoting != 2 && !heredoc) {
            /* single quote toggle -- not inside double quotes */
            quoting = (quoting == 1) ? 0 : 1;
            s++;
        } else if (*s == '"' && quoting != 1 && !heredoc) { /* double quote toggle -- not inside single quotes */
            quoting = (quoting == 2) ? 0 : 2;
            s++;
        } else if (quoting == 1) { /* inside single quotes, everything is literal */
            EMIT(*s);
            s++;
        } else if (*s == '\\' && s[1] &&
                   (!heredoc || s[1] == '$' || s[1] == '\\' || s[1] == '`')) {
            /* backslash escape -- outside single quotes */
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
                snprintf(num_buf, sizeof(num_buf), "%ld", arith_eval(s));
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
                int k, f = (quoting == 0) ? (M_SPLIT | M_GLOB) : 0;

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
                    int k, f = (quoting == 0) ? (M_SPLIT | M_GLOB) : 0;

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
                int f = (quoting == 0) ? (M_SPLIT | M_GLOB) : 0;

                for (vi = 0; vi < vlen; vi++)
                    EMITF(value[vi], f);
            }
        } else {
            /* ordinary character: unquoted, a glob metachar here is active */
            EMITF(*s, quoting == 0 ? M_GLOB : 0);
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
    return expand_core(s, NULL, 0);
}

/*
 * expand a here-document body: $ expansions as in a double-quoted word, but
 * quotes are literal and no field splitting happens.
 */
static char *
expand_heredoc(const char *s)
{
    return expand_core(s, NULL, 1);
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

    exp = expand_core(s, &mask, 0);
    ifs = cur_ifs();

    while (exp[i]) {
        int start;

        while (exp[i] && (mask[i] & M_SPLIT) && is_ifs(exp[i], ifs))
            i++;			/* skip a run of splittable IFS */
        if (!exp[i])
            break;
        start = i;
        while (exp[i] && !((mask[i] & M_SPLIT) && is_ifs(exp[i], ifs)))
            i++;
        if (*argc < max) {
            int len = i - start;
            int globbed = 0;

#ifdef PORT_HAVE_GLOB
            globbed = glob_expand(exp + start, mask + start, len,
                                  argv, argc, max);
#endif
            if (!globbed) {
                char *w = arena_alloc(len + 1);

                memcpy(w, exp + start, len);
                w[len] = '\0';
                argv[(*argc)++] = w;
            }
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
        /* Shift the fields down over the dead scratch. Globbing can sort its
         * matches, so the fields are not in allocation order; find the lowest
         * address among them as the block base rather than assuming argv[first].
         */
        char *wfirst = argv[first];
        int wbytes, k;

        for (k = first + 1; k < *argc; k++)
            if (argv[k] < wfirst)
                wfirst = argv[k];
        wbytes = arena_off - (int)(wfirst - arena);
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

/*
 * Remembered command lookups. A bare name's resolved path is kept here so a
 * repeated lookup skips the PATH walk, the cache the hash builtin manages. A
 * name with a slash is never cached, since it names its own path. The table is
 * small and fixed; when it is full a new name simply goes uncached.
 *
 * NHASH and HASHPATH are kept deliberately small: the table is static, and a
 * freestanding platform maps the image into a fixed window and zero-fills the rest
 * as bss, so a large static can push the image past that window (see
 * PORTING.md). The cost is that a resolved path longer than HASHPATH (a deep
 * PATH entry) is not cached and gets walked again each lookup, a quiet miss on
 * a hosted system and a non-issue on the tiny ones the cap is sized for.
 */
/* Overridable; see the size-tuning block near the top of the file. */
#ifndef NHASH
#define NHASH 16
#endif
#ifndef HASHPATH
#define HASHPATH 256			/* a longer resolved path just goes uncached */
#endif
static struct {
    char used;
    char name[MAXVARNAME];
    char path[HASHPATH];
} hashtab[NHASH];

/* Set only while the hash builtin resolves a name, so a plain lookup for which,
 * type or command -v does not quietly fill the table behind the user's back. */
static int which_remember;

static const char *
hash_find(const char *name)
{
    int i;

    for (i = 0; i < NHASH; i++)
        if (hashtab[i].used && strcmp(hashtab[i].name, name) == 0)
            return hashtab[i].path;
    return NULL;
}

static void
hash_remove(const char *name)
{
    int i;

    for (i = 0; i < NHASH; i++)
        if (hashtab[i].used && strcmp(hashtab[i].name, name) == 0)
            hashtab[i].used = 0;
}

static void
hash_store(const char *name, const char *path)
{
    int i, slot = -1;

    if ((int)strlen(name) >= MAXVARNAME || (int)strlen(path) >= HASHPATH)
        return;
    for (i = 0; i < NHASH; i++) {
        if (hashtab[i].used && strcmp(hashtab[i].name, name) == 0) {
            slot = i;
            break;
        }
        if (slot < 0 && !hashtab[i].used)
            slot = i;
    }
    if (slot < 0)
        return;				/* table full: leave this name uncached */
    hashtab[slot].used = 1;
    memcpy(hashtab[slot].name, name, strlen(name) + 1);
    memcpy(hashtab[slot].path, path, strlen(path) + 1);
}

static void
hash_clear(void)
{
    int i;

    for (i = 0; i < NHASH; i++)
        hashtab[i].used = 0;
}

/*
 * which_path - find where a command name resolves as an external, for which.
 *
 * A name with a slash is a path, tested as given. A bare name is searched along
 * PATH the way a spawn resolves it: each entry joined to the name and offered to
 * port_can_exec, the first that runs winning. A hashed name returns from the
 * table without a PATH walk; a walked name is cached only while which_remember
 * is set (the hash builtin), so a plain which/type query does not fill it. The
 * resolved path is written into buf (cap bytes). Returns 1 and fills buf on a
 * hit, 0 on none.
 */
static int
which_path(const char *name, char *buf, int cap)
{
    const char *path, *p, *q, *s, *hit;
    int n;

    if (strchr(name, '/')) {
        for (n = 0, s = name; *s && n < cap - 1; s++)
            buf[n++] = *s;
        buf[n] = '\0';
        return port_can_exec(buf);
    }
    if ((hit = hash_find(name)) != NULL) {
        for (n = 0; hit[n] && n < cap - 1; n++)
            buf[n] = hit[n];
        buf[n] = '\0';
        return 1;
    }
    path = get_var("PATH");
    if (path == NULL)
        return 0;
    for (p = path; *p;) {
        q = p;
        n = 0;
        while (*q && *q != PORT_PATH_SEP && n < cap - 1)
            buf[n++] = *q++;
        while (*q && *q != PORT_PATH_SEP)	/* drop an over-long entry's tail */
            q++;
        if (n == 0 && cap > 1)
            buf[n++] = '.';		/* an empty entry means the current dir */
        if (n < cap - 1)
            buf[n++] = '/';
        for (s = name; *s && n < cap - 1; s++)
            buf[n++] = *s;
        buf[n] = '\0';
        if (port_can_exec(buf)) {
            if (which_remember)
                hash_store(name, buf);	/* remember the lookup */
            return 1;
        }
        p = (*q == PORT_PATH_SEP) ? q + 1 : q;
    }
    return 0;
}

/*
 * command_describe - the -v and -V reporting of the command builtin.
 *
 * For each name, -v prints the bare name for a builtin or function and the
 * resolved path for an external, and nothing for a name that does not resolve,
 * leaving a non-zero status. -V (verbose) phrases each as a kind, the way type
 * does. Sets last_status: 0 when every name resolved, 1 when one did not.
 */
static void
command_describe(int verbose, char **names)
{
    char path[MAXLINE];
    int i;

    last_status = 0;
    for (i = 0; names[i]; i++) {
        const char *nm = names[i];

        if (lookup_builtin(nm) >= 0) {
            if (verbose)
                fprintf(jout, "%s is a shell builtin\n", nm);
            else
                fprintf(jout, "%s\n", nm);
        } else if (findfunc(nm) != NULL) {
            if (verbose)
                fprintf(jout, "%s is a shell function\n", nm);
            else
                fprintf(jout, "%s\n", nm);
        } else if (which_path(nm, path, sizeof path)) {
            if (verbose)
                fprintf(jout, "%s is %s\n", nm, path);
            else
                fprintf(jout, "%s\n", path);
        } else {
            if (verbose)
                fprintf(jout, "%s: not found\n", nm);
            last_status = 1;	/* -v prints nothing for a name not found */
        }
    }
}

/*
 * find_alias - the index of the alias named name, or -1 if there is none.
 */
static int
find_alias(const char *name)
{
    int i;

    for (i = 0; i < nalias; i++)
        if (strcmp(aliases[i].name, name) == 0)
            return i;
    return -1;
}

/*
 * set_alias - define or redefine name as value. Returns 0 on success, -1 if the
 * name or value is too long or the table is full.
 */
static int
set_alias(const char *name, const char *value)
{
    int i;

    if (strlen(name) >= ALIAS_NAME_MAX || strlen(value) >= ALIAS_VAL_MAX)
        return -1;
    i = find_alias(name);
    if (i < 0) {
        if (nalias >= MAXALIAS)
            return -1;
        i = nalias++;
        strcpy(aliases[i].name, name);
    }
    strcpy(aliases[i].value, value);
    return 0;
}

/*
 * del_alias - remove the alias named name. Returns 0 if it existed, -1 if not.
 */
static int
del_alias(const char *name)
{
    int i = find_alias(name);

    if (i < 0)
        return -1;
    aliases[i] = aliases[--nalias];	/* fill the hole with the last entry */
    return 0;
}

/*
 * print_alias - write one alias as `name=value` to standard output, the form
 * `alias` with no operands prints and that a later `alias` could read back.
 */
static void
print_alias(const struct alias *a)
{
    fputs("alias ", jout);
    fputs(a->name, jout);
    fputc('=', jout);
    fputs(a->value, jout);
    fputc('\n', jout);
}

/*
 * alias_expand - if argv[0] names an alias, replace it with the alias text
 * split on whitespace, prepended to the remaining arguments, and repeat on the
 * new first word. A name already expanded on this command is not expanded
 * again, so `alias ls='ls -l'` and mutually recursive aliases both terminate.
 * The new argv is arena-allocated above the parse tree. Returns the argv to run
 * and writes its count through pargc; returns argv unchanged when argv[0] is
 * not an alias.
 */
static char **
alias_expand(int *pargc, char **argv)
{
    const char *seen[MAXALIAS];	/* names expanded so far, to stop recursion */
    int nseen = 0;
    int i, j;

    for (;;) {
        int ai = argv[0] ? find_alias(argv[0]) : -1;
        char *words[ALIAS_VAL_MAX / 2 + 1];
        int nwords = 0;
        char *buf, *p;
        char **out;
        int argc = *pargc;

        if (ai < 0)
            return argv;
        for (j = 0; j < nseen; j++)
            if (strcmp(seen[j], argv[0]) == 0)
                return argv;	/* already expanded: stop */
        if (nseen < MAXALIAS)
            seen[nseen++] = aliases[ai].name;

        /* split a private copy of the value on whitespace into words */
        buf = arena_alloc(strlen(aliases[ai].value) + 1);
        strcpy(buf, aliases[ai].value);
        p = buf;
        while (*p) {
            while (*p == ' ' || *p == '\t')
                *p++ = '\0';
            if (*p == '\0')
                break;
            words[nwords++] = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
        }
        if (nwords == 0)
            return argv;	/* an empty alias expands to nothing usable */

        /* build words + argv[1..], NULL-terminated */
        out = arena_alloc((size_t)(nwords + argc) * sizeof(*out));
        for (i = 0; i < nwords; i++)
            out[i] = words[i];
        for (j = 1; j < argc; j++)
            out[nwords + j - 1] = argv[j];
        out[nwords + argc - 1] = NULL;
        argv = out;
        *pargc = nwords + argc - 1;
    }
}

/*
 * test_unary - a unary test operator (op like "-f") on arg. Returns 1 true,
 * 0 false, -1 if op is not a unary operator.
 */
static int
test_unary(const char *op, const char *arg)
{
    if (op[0] != '-' || op[1] == '\0' || op[2] != '\0')
        return -1;
    switch (op[1]) {
    case 'z': return arg[0] == '\0';
    case 'n': return arg[0] != '\0';
    case 'e': return (port_filestat(arg) & PORT_F_EXIST) != 0;
    case 'f': return (port_filestat(arg) & PORT_F_REG) != 0;
    case 'd': return (port_filestat(arg) & PORT_F_DIR) != 0;
    case 'r': return (port_filestat(arg) & PORT_F_READ) != 0;
    case 'w': return (port_filestat(arg) & PORT_F_WRITE) != 0;
    case 'x': return (port_filestat(arg) & PORT_F_EXEC) != 0;
    default:  return -1;
    }
}

/*
 * test_binary - a binary test operator on l and r. The string operators are =,
 * == and !=; the integer ones are -eq -ne -lt -le -gt -ge. Returns 1 true,
 * 0 false, -1 if op is not a binary operator.
 */
static int
test_binary(const char *l, const char *op, const char *r)
{
    if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0)
        return strcmp(l, r) == 0;
    if (strcmp(op, "!=") == 0)
        return strcmp(l, r) != 0;
    if (strcmp(op, "-eq") == 0) return atol(l) == atol(r);
    if (strcmp(op, "-ne") == 0) return atol(l) != atol(r);
    if (strcmp(op, "-lt") == 0) return atol(l) <  atol(r);
    if (strcmp(op, "-le") == 0) return atol(l) <= atol(r);
    if (strcmp(op, "-gt") == 0) return atol(l) >  atol(r);
    if (strcmp(op, "-ge") == 0) return atol(l) >= atol(r);
    return -1;
}

/*
 * test_eval - evaluate the operands a[0..n-1] by the POSIX test rules for up to
 * four operands, including "!" negation and "( expr )" grouping. Returns 0 for
 * true, 1 for false, 2 on a syntax error (mapping straight to an exit status).
 */
static int
test_eval(int n, char **a)
{
    int r;

    switch (n) {
    case 0:
        return 1;			/* no expression is false */
    case 1:
        return a[0][0] != '\0' ? 0 : 1;	/* a non-empty string is true */
    case 2:
        if (strcmp(a[0], "!") == 0) {
            r = test_eval(1, a + 1);
            return r == 2 ? 2 : !r;
        }
        r = test_unary(a[0], a[1]);
        return r < 0 ? 2 : !r;
    case 3:
        r = test_binary(a[0], a[1], a[2]);
        if (r >= 0)
            return !r;
        if (strcmp(a[0], "!") == 0) {
            r = test_eval(2, a + 1);
            return r == 2 ? 2 : !r;
        }
        if (strcmp(a[0], "(") == 0 && strcmp(a[2], ")") == 0)
            return test_eval(1, a + 1);
        return 2;
    case 4:
        if (strcmp(a[0], "!") == 0) {
            r = test_eval(3, a + 1);
            return r == 2 ? 2 : !r;
        }
        if (strcmp(a[0], "(") == 0 && strcmp(a[3], ")") == 0)
            return test_eval(2, a + 1);
        return 2;
    default:
        return 2;			/* more than four operands: unsupported */
    }
}

/*
 * printf_fmt - run the format once, pulling arguments from argv at *ai and
 * writing to stdout. Handles the \n \t \r \\ \a \b \f \v \0 escapes and the
 * %s %d %i %o %x %X %c conversions and %%; a missing argument reads as "" or 0.
 * Width and precision are not supported. Returns 1 if the format held a
 * conversion, so the caller knows whether to repeat it over remaining args.
 */
static int
printf_fmt(const char *fmt, char **argv, int *ai)
{
    const char *f = fmt;
    char numbuf[32];
    int had_conv = 0;

    while (*f) {
        if (*f == '\\') {
            f++;
            switch (*f) {
            case 'n':  fputc('\n', jout); break;
            case 't':  fputc('\t', jout); break;
            case 'r':  fputc('\r', jout); break;
            case 'a':  fputc('\a', jout); break;
            case 'b':  fputc('\b', jout); break;
            case 'f':  fputc('\f', jout); break;
            case 'v':  fputc('\v', jout); break;
            case '0':  fputc('\0', jout); break;
            case '\\': fputc('\\', jout); break;
            case '\0': fputc('\\', jout); continue;	/* trailing backslash */
            default:   fputc('\\', jout); fputc(*f, jout); break;
            }
            f++;
        } else if (*f == '%') {
            char conv;
            const char *arg;

            f++;
            if (*f == '%') {
                fputc('%', jout);
                f++;
                continue;
            }
            had_conv = 1;
            conv = *f ? *f : 's';
            arg = argv[*ai] ? argv[*ai] : "";
            if (argv[*ai])
                (*ai)++;
            switch (conv) {
            case 's':
                fputs(arg, jout);
                break;
            case 'd': case 'i':
                snprintf(numbuf, sizeof numbuf, "%ld", atol(arg));
                fputs(numbuf, jout);
                break;
            case 'o':
                snprintf(numbuf, sizeof numbuf, "%lo", (unsigned long)atol(arg));
                fputs(numbuf, jout);
                break;
            case 'x':
                snprintf(numbuf, sizeof numbuf, "%lx", (unsigned long)atol(arg));
                fputs(numbuf, jout);
                break;
            case 'X':
                snprintf(numbuf, sizeof numbuf, "%lX", (unsigned long)atol(arg));
                fputs(numbuf, jout);
                break;
            case 'c':
                fputc(arg[0], jout);
                break;
            default:
                fputc('%', jout);
                fputc(conv, jout);
                break;
            }
            if (*f)
                f++;
        } else {
            fputc(*f++, jout);
        }
    }
    return had_conv;
}

/*
 * getopts - the POSIX option parser, for a script that reads its own flags.
 *
 * Each call returns the next option of the arguments into the named variable,
 * with its value, when it takes one, in OPTARG, and advances OPTIND over what it
 * consumed. A letter in optstring followed by ':' takes an argument; a leading
 * ':' in optstring turns on silent error reporting. Options group behind one
 * '-', so -ab is -a then -b; the position within such a group is kept between
 * calls and reset when a script sets OPTIND back to 1. With no arguments after
 * the variable name it reads the positional parameters. Returns 0 while an
 * option is found (an error one included), 1 when the options are exhausted.
 */
static int go_optpos = 1;	/* index of the next option char in the current arg */
static int go_optind_seen;	/* the OPTIND we left, to spot a script's reset */
static char **go_args_base;	/* the positional array last scanned */
static int go_nargs_seen;	/* its count, to spot a `set --` between calls */

static void
getopts_err(const char *what, int c)
{
    char msg[64];
    int n = snprintf(msg, sizeof msg, "jsh: %s -- %c\n", what, c);

    if (n > 0)
        full_write(STDERR_FILENO, msg, (size_t)n);
}

static int
sh_getopts(char **argv)
{
    const char *optstring = argv[1], *name = argv[2], *v, *t;
    char **args;
    int nargs, optind, silent, optc;
    char val[2], numbuf[16];

    if (optstring == NULL || name == NULL) {
        static const char u[] = "usage: getopts optstring name [arg ...]\n";
        full_write(STDERR_FILENO, u, sizeof u - 1);
        return 2;
    }
    silent = (optstring[0] == ':');

    if (argv[3] != NULL) {		/* parse the given args */
        args = argv + 3;
        for (nargs = 0; args[nargs]; nargs++)
            ;
    } else {				/* else the positional parameters */
        args = pos_params;
        nargs = pos_nparams;
        /* `set --` builds a fresh array: a changed base or count means a new
         * set of parameters, so restart even when OPTIND still reads 1 from a
         * partly consumed group. The explicit-args form above is re-expanded
         * each call, so it is deliberately not compared this way. */
        if (args != go_args_base || nargs != go_nargs_seen)
            go_optpos = 1;
        go_args_base = args;
        go_nargs_seen = nargs;
    }

    v = get_var("OPTIND");
    optind = v ? atoi(v) : 1;
    if (optind < 1)
        optind = 1;
    if (optind != go_optind_seen)	/* a reset (OPTIND=1) restarts the group */
        go_optpos = 1;

    val[1] = '\0';
    for (;;) {
        const char *arg;
        const char *spec = NULL;

        if (optind - 1 >= nargs)
            goto nomore;
        arg = args[optind - 1];
        if (go_optpos == 1) {
            if (arg[0] != '-' || arg[1] == '\0')
                goto nomore;		/* a non-option, or a lone "-" */
            if (arg[1] == '-' && arg[2] == '\0') {
                optind++;		/* step over "--" and stop */
                goto nomore;
            }
        }
        optc = (unsigned char)arg[go_optpos];

        for (t = optstring + (silent ? 1 : 0); *t; t++) {
            if (*t == ':')
                continue;
            if ((unsigned char)*t == optc) {
                spec = t;
                break;
            }
        }
        if (spec == NULL) {			/* an option not in optstring */
            val[0] = '?';
            set_var(name, val);
            if (silent) {
                val[0] = (char)optc;
                set_var("OPTARG", val);
            } else {
                getopts_err("illegal option", optc);
                del_var("OPTARG");
            }
            if (arg[++go_optpos] == '\0') {
                optind++;
                go_optpos = 1;
            }
            goto found;
        }
        if (spec[1] == ':') {			/* the option wants an argument */
            if (arg[go_optpos + 1] != '\0') {	/* attached to this arg */
                set_var("OPTARG", &arg[go_optpos + 1]);
                optind++;
                go_optpos = 1;
            } else if (optind < nargs) {	/* taken from the next arg */
                set_var("OPTARG", args[optind]);
                optind += 2;
                go_optpos = 1;
            } else {				/* none left to take */
                if (silent) {
                    val[0] = ':';
                    set_var(name, val);
                    val[0] = (char)optc;
                    set_var("OPTARG", val);
                } else {
                    getopts_err("option requires an argument", optc);
                    val[0] = '?';
                    set_var(name, val);
                    del_var("OPTARG");
                }
                optind++;
                go_optpos = 1;
                goto found;
            }
            val[0] = (char)optc;
            set_var(name, val);
            goto found;
        }
        val[0] = (char)optc;			/* a plain flag, no argument */
        set_var(name, val);
        del_var("OPTARG");			/* it carries no argument */
        if (arg[++go_optpos] == '\0') {
            optind++;
            go_optpos = 1;
        }
        goto found;
    }

found:
    snprintf(numbuf, sizeof numbuf, "%d", optind);
    set_var("OPTIND", numbuf);
    go_optind_seen = optind;
    return 0;

nomore:
    snprintf(numbuf, sizeof numbuf, "%d", optind);
    set_var("OPTIND", numbuf);
    go_optind_seen = optind;
    return 1;
}

/*
 * The `path` built-in and its helpers. PATH is a shell variable kept in the
 * platform's native format: entries joined by PORT_PATH_SEP (';' on DOS and
 * Windows, ':' elsewhere), each entry as the OS writes it, so a spawn resolves
 * against it unchanged. The built-in edits it by whole entries, so a script
 * stays portable without naming the separator or minding backslashes; it is the
 * portable stand-in for `PATH=$PATH:dir`, a deliberate deviation from bash.
 */

/*
 * path_entry_eq - does the entry a[0..alen) name the same directory as the
 * NUL-terminated b? '\' and '/' compare equal, so a native "C:\bin" matches the
 * same path written "C:/bin". Where PORT_PATH_NOCASE is set (DOS, Windows) the
 * compare also ignores ASCII case; otherwise it is case-sensitive (POSIX).
 */
static int
path_entry_eq(const char *a, int alen, const char *b)
{
    int i;

    for (i = 0; i < alen && b[i]; i++) {
        char ca = (a[i] == '\\') ? '/' : a[i];
        char cb = (b[i] == '\\') ? '/' : b[i];
#ifdef PORT_PATH_NOCASE
        if (ca >= 'A' && ca <= 'Z')
            ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z')
            cb += 'a' - 'A';
#endif
        if (ca != cb)
            return 0;
    }
    return i == alen && b[i] == '\0';
}

/*
 * path_contains - is dir already an entry of the PATH string path? dir is
 * NUL-terminated; path is split on PORT_PATH_SEP. A NULL path holds nothing.
 */
static int
path_contains(const char *path, const char *dir)
{
    const char *p = path, *q;

    if (path == NULL)
        return 0;
    while (*p) {
        for (q = p; *q && *q != PORT_PATH_SEP; q++)
            ;
        if (path_entry_eq(p, (int)(q - p), dir))
            return 1;
        p = (*q == PORT_PATH_SEP) ? q + 1 : q;
    }
    return 0;
}

/*
 * path_append_str - append the NUL-terminated entry dir to dst, inserting a
 * separator first when dst is not empty. dst must have room.
 */
static void
path_append_str(char *dst, const char *dir)
{
    size_t n = strlen(dst);

    if (n)
        dst[n++] = PORT_PATH_SEP;
    strcpy(dst + n, dir);
}

/*
 * do_path - run the `path` built-in. With no operand it lists the entries one
 * per line, shown with '/' separators. Otherwise argv[1] is a verb:
 *   add DIR...      append each DIR not already present
 *   prepend DIR...  put each DIR not already present at the front, in order
 *   rm DIR...       drop every entry that matches a DIR
 *   set DIR...      replace PATH with the given DIRs
 * An edit keeps PATH exported, so a spawned child sees the change. Returns the
 * status to report.
 */
static int
do_path(char *argv[])
{
    const char *cur = get_var("PATH");
    const char *verb = argv[1];
    size_t need;
    char *np;
    int i;

    if (verb == NULL) {			/* list */
        const char *p = cur ? cur : "", *q, *s;

        while (*p) {
            for (q = p; *q && *q != PORT_PATH_SEP; q++)
                ;
            if (q == p) {
                fputc('.', jout);		/* an empty entry means the current dir */
            } else {
                for (s = p; s < q; s++)
                    fputc(*s == '\\' ? '/' : *s, jout);
            }
            fputc('\n', jout);
            p = (*q == PORT_PATH_SEP) ? q + 1 : q;
        }
        return 0;
    }

    if (strcmp(verb, "add") && strcmp(verb, "prepend") &&
        strcmp(verb, "rm") && strcmp(verb, "set")) {
        fprintf(stderr, "path: usage: path [add|prepend|rm|set dir ...]\n");
        return 2;
    }

    need = (cur ? strlen(cur) : 0) + 2;
    for (i = 2; argv[i]; i++)
        need += strlen(argv[i]) + 1;
    np = malloc(need);
    np[0] = '\0';

    if (strcmp(verb, "set") == 0) {
        for (i = 2; argv[i]; i++)
            if (!path_contains(np, argv[i]))
                path_append_str(np, argv[i]);
    } else if (strcmp(verb, "add") == 0) {
        if (cur)
            strcpy(np, cur);
        for (i = 2; argv[i]; i++)
            if (!path_contains(np, argv[i]))
                path_append_str(np, argv[i]);
    } else if (strcmp(verb, "prepend") == 0) {
        for (i = 2; argv[i]; i++)
            if (!path_contains(np, argv[i]) && !path_contains(cur, argv[i]))
                path_append_str(np, argv[i]);
        if (cur && *cur) {
            size_t n = strlen(np);

            if (n)
                np[n++] = PORT_PATH_SEP;
            strcpy(np + n, cur);
        }
    } else {				/* rm */
        const char *p = cur ? cur : "", *q;

        while (*p) {
            int keep = 1, k;

            for (q = p; *q && *q != PORT_PATH_SEP; q++)
                ;
            for (k = 2; argv[k]; k++)
                if (path_entry_eq(p, (int)(q - p), argv[k])) {
                    keep = 0;
                    break;
                }
            if (keep) {
                size_t n = strlen(np);

                if (n)
                    np[n++] = PORT_PATH_SEP;
                memcpy(np + n, p, q - p);
                np[n + (q - p)] = '\0';
            }
            p = (*q == PORT_PATH_SEP) ? q + 1 : q;
        }
    }

    set_var("PATH", np);		/* also clears the which/hash cache */
    export_var("PATH");
    free(np);
    return 0;
}

/*
 * run_text - parse and run shell text in the current shell, for eval and the
 * dot command. The text is scanned in place; lex_from_string keeps the lexer
 * from pulling outer continuation lines, so an unterminated compound reports a
 * syntax error here rather than swallowing the next line of real input. A local
 * setjmp catches that error, since the parser's normal landing pad belongs to a
 * p_program call that has already returned. The whole text is parsed into one
 * tree above the caller's arena mark and reclaimed afterward, so, like command
 * substitution, it is bounded by the arena. Returns the status of the last
 * command, or 2 on a parse error.
 */
static int
run_text(const char *text)
{
    char *save_lexpos = lexpos;
    struct token save_cur = cur_tok, save_peek = peek_tok;
    int save_have = have_peek, save_blocks = open_blocks;
    int save_strf = lex_from_string, mark = arena_off;
    jmp_buf save_jmp;
    struct node *tree;

    memcpy(save_jmp, j_parser_top, sizeof j_parser_top);
    lexpos = (char *)text;
    have_peek = 0;
    open_blocks = 0;
    lex_from_string = 1;
    if (setjmp(j_parser_top) == 0) {
        tree = p_list();
        execute_tree(tree, 0);
    } else {
        last_status = 2;	/* syntaxerror already printed the reason */
    }
    arena_off = mark;		/* reclaim the text's parse tree */
    memcpy(j_parser_top, save_jmp, sizeof j_parser_top);
    lex_from_string = save_strf;
    lexpos = save_lexpos;
    cur_tok = save_cur;
    peek_tok = save_peek;
    have_peek = save_have;
    open_blocks = save_blocks;
    return last_status;
}

/*
 * do_eval - the eval built-in. Joins its arguments with single spaces into one
 * string and runs it as shell input. With no arguments it does nothing and
 * succeeds.
 */
static int
do_eval(char *argv[])
{
    int i, len = 0;
    char *buf, *p;

    if (argv[1] == NULL)
        return 0;
    for (i = 1; argv[i]; i++)
        len += (int)strlen(argv[i]) + 1;	/* +1 for a separator or the NUL */
    buf = arena_alloc(len);
    p = buf;
    for (i = 1; argv[i]; i++) {
        if (i > 1)
            *p++ = ' ';
        strcpy(p, argv[i]);
        p += strlen(argv[i]);
    }
    *p = '\0';
    return run_text(buf);
}

/*
 * do_source - the dot (.) built-in: read a file and run it in the current
 * shell. The whole file is read into memory and run as one text, so its parse
 * tree is bounded by the arena like eval's. The optional operands after the
 * file name are not installed as positional parameters; the file sees the
 * caller's parameters unchanged. Returns the status of the last command, 2 on a
 * parse error, or 1 if the file cannot be opened or read.
 */
static int
do_source(char *argv[])
{
    int fd, cap = 1024, len = 0, status;
    long n;
    char *buf;

    if (argv[1] == NULL) {
        fprintf(stderr, ".: filename argument required\n");
        return 2;
    }
    fd = port_open_read(argv[1]);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    buf = malloc(cap);
    if (buf == NULL) {
        port_close(fd);
        return 1;
    }
    for (;;) {
        if (len + 1 >= cap) {		/* keep room for the NUL */
            char *nb = realloc(buf, cap *= 2);
            if (nb == NULL) {
                free(buf);
                port_close(fd);
                return 1;
            }
            buf = nb;
        }
        n = port_read(fd, buf + len, cap - 1 - len);
        if (n < 0) {
            perror(argv[1]);
            free(buf);
            port_close(fd);
            return 1;
        }
        if (n == 0)
            break;
        len += (int)n;
    }
    port_close(fd);
    buf[len] = '\0';
    status = run_text(buf);
    free(buf);
    return status;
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
    case B_CD: /* built-in command: cd [dir]: dir, else $HOME */
        {
            const char *target = argv[1];

            /* No operand means go home: a shell HOME if one is set, else the
             * HOME in the environment, the way a login shell reads it. */
            if (target == NULL) {
                target = get_var("HOME");
                if (target != NULL && target[0] == '\0')
                    target = NULL;	/* an empty HOME counts as unset */
            }
            if (target == NULL) {
                fprintf(stderr, "cd: HOME not set\n");
                last_status = 1;
            } else if (port_chdir(target) < 0) {
                perror(target);
                last_status = 1;
            } else {
                set_pwd(target);	/* cd moved: keep $PWD current */
            }
        }
        break;
    case B_PWD: /* built-in command: pwd */
        {
            char buf[MAXLINE];

            if (port_getcwd(buf, sizeof buf)) {
                fprintf(jout, "%s\n", buf);
            } else {
                fprintf(stderr, "pwd: cannot determine current directory\n");
                last_status = 1;
            }
        }
        break;
    case B_BREAK:    /* break [n]: exit the n innermost enclosing loops */
    case B_CONTINUE: /* continue [n]: skip to the next pass of the nth loop */
        if (loop_depth == 0) {
            full_write(STDOUT_FILENO, argv[0], strlen(argv[0]));
            fprintf(jout, ": only meaningful in a loop\n");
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
            fprintf(jout, ": only meaningful in a function\n");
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
            fprintf(jout, ": only meaningful in a function\n");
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
                fprintf(jout, "kill: not supported in this build\n");
                last_status = 1;
            }
        } else {
            fprintf(jout, "usage: kill handle [status]\n");
            last_status = 1;
        }
        break;
#endif
    case B_EXPORT: /* export NAME[=value] ...: mark vars for the environment */
        if (argv[1] == NULL) {
            char **env = build_env();
            int i;

            for (i = 0; env[i]; i++)
                fprintf(jout, "export %s\n", env[i]);
            free_env(env);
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
    case B_UNSET: /* unset NAME ...: drop a shell variable (and its export) */
        {
            int i;

            for (i = 1; argv[i]; i++)
                del_var(argv[i]);
        }
        last_status = 0;
        break;
    case B_WHICH: /* which NAME ...: show how each name resolves */
        {
            char path[MAXLINE];
            int i;

            last_status = 0;
            for (i = 1; argv[i]; i++) {
                if (lookup_builtin(argv[i]) >= 0) {
                    fprintf(jout, "%s: shell builtin\n", argv[i]);
                } else if (findfunc(argv[i]) != NULL) {
                    fprintf(jout, "%s: shell function\n", argv[i]);
                } else if (which_path(argv[i], path, sizeof path)) {
                    fprintf(jout, "%s\n", path);
                } else {
                    fprintf(jout, "%s: not found\n", argv[i]);
                    last_status = 1;
                }
            }
        }
        break;
    case B_TYPE: /* type NAME ...: say what kind of name each is */
        {
            char path[MAXLINE];
            int i;

            last_status = 0;
            for (i = 1; argv[i]; i++) {
                if (lookup_builtin(argv[i]) >= 0) {
                    fprintf(jout, "%s is a shell builtin\n", argv[i]);
                } else if (findfunc(argv[i]) != NULL) {
                    fprintf(jout, "%s is a shell function\n", argv[i]);
                } else if (which_path(argv[i], path, sizeof path)) {
                    fprintf(jout, "%s is %s\n", argv[i], path);
                } else {
                    fprintf(jout, "%s: not found\n", argv[i]);
                    last_status = 1;
                }
            }
        }
        break;
    case B_HASH: /* hash [-r] [name ...]: cache or show command lookups */
        {
            char path[MAXLINE];
            int i;

            last_status = 0;
            if (argv[1] == NULL) {
                /* No argument lists the remembered lookups. */
                int any = 0;

                for (i = 0; i < NHASH; i++)
                    if (hashtab[i].used) {
                        fprintf(jout, "%s\t%s\n", hashtab[i].name, hashtab[i].path);
                        any = 1;
                    }
                if (!any)
                    fprintf(jout, "hash: table empty\n");
            } else if (strcmp(argv[1], "-r") == 0) {
                hash_clear();		/* forget every remembered lookup */
            } else {
                /* Each name is looked up fresh and remembered, or reported. */
                which_remember = 1;
                for (i = 1; argv[i]; i++) {
                    hash_remove(argv[i]);
                    if (!which_path(argv[i], path, sizeof path)) {
                        fprintf(jout, "%s: not found\n", argv[i]);
                        last_status = 1;
                    }
                }
                which_remember = 0;
            }
        }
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
    case B_GETOPTS: /* getopts optstring name [arg ...]: parse one option */
        last_status = sh_getopts(argv);
        break;
    case B_PRINTF: /* printf FORMAT [arg ...]: formatted output */
        {
            int ai = 2;

            if (argv[1] == NULL) {
                fprintf(stderr, "usage: printf format [arg ...]\n");
                last_status = 2;
                break;
            }
            /* Reuse the format over the arguments, at least once, the way
             * printf(1) does; stop when a cycle consumes no argument. */
            do {
                if (!printf_fmt(argv[1], argv, &ai))
                    break;
            } while (argv[ai] != NULL);
            last_status = 0;
        }
        break;
    case B_ECHO: /* echo [-n] [arg ...]: write the args separated by spaces */
        {
            int i = 1, nflag = 0;

            if (argv[1] != NULL && strcmp(argv[1], "-n") == 0) {
                nflag = 1;	/* -n drops the trailing newline */
                i = 2;
            }
            for (; argv[i] != NULL; i++) {
                fputs(argv[i], jout);
                if (argv[i + 1] != NULL)
                    fputc(' ', jout);
            }
            if (!nflag)
                fputc('\n', jout);
            last_status = 0;
        }
        break;
    case B_READ: /* read NAME ...: a line from stdin, split by whitespace */
        {
            char rbuf[MAXLINE];
            char *p;
            int rn = 0, e = 0, vi;
            char c;

            if (argv[1] == NULL) {
                fprintf(stderr, "usage: read name ...\n");
                last_status = 2;
                break;
            }
            for (;;) {			/* one line, newline dropped */
                e = (int)port_read(STDIN_FILENO, &c, 1);
                if (e <= 0 || c == '\n')
                    break;
                if (rn < (int)sizeof rbuf - 1)
                    rbuf[rn++] = c;
            }
            rbuf[rn] = '\0';
            if (e <= 0 && rn == 0) {	/* end of input, nothing read */
                last_status = 1;
                break;
            }
            /* Split among the names; the last name takes the remainder, with
             * surrounding whitespace trimmed. Short of names, the rest get "". */
            p = rbuf;
            for (vi = 1; argv[vi] != NULL; vi++) {
                char *start, *end;

                while (*p == ' ' || *p == '\t')
                    p++;
                start = p;
                if (argv[vi + 1] == NULL) {	/* last name: the remainder */
                    end = start + strlen(start);
                    while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
                        end--;
                    *end = '\0';
                } else {
                    while (*p && *p != ' ' && *p != '\t')
                        p++;
                    if (*p)
                        *p++ = '\0';
                }
                set_var(argv[vi], start);
            }
            last_status = 0;
        }
        break;
    case B_SHIFT: /* shift [n]: drop the first n positional parameters */
        {
            int nsh = argv[1] ? atoi(argv[1]) : 1;

            if (nsh < 0 || nsh > pos_nparams) {
                fprintf(stderr, "shift: %s: out of range\n",
                        argv[1] ? argv[1] : "1");
                last_status = 1;
            } else {
                pos_params += nsh;	/* base array stays for free_pos_owned */
                pos_nparams -= nsh;
                last_status = 0;
            }
        }
        break;
    case B_TEST:    /* test EXPR: evaluate a conditional expression */
    case B_BRACKET: /* [ EXPR ]: test with a closing bracket */
        {
            int n = 0;
            char **a = argv + 1;

            while (a[n])
                n++;
            if (id == B_BRACKET) {
                if (n == 0 || strcmp(a[n - 1], "]") != 0) {
                    fprintf(stderr, "[: missing ']'\n");
                    last_status = 2;
                    break;
                }
                n--;		/* drop the closing bracket */
            }
            last_status = test_eval(n, a);
        }
        break;
    case B_ALIAS: /* alias [name[=value] ...]: define or show aliases */
        last_status = 0;
        if (argv[1] == NULL) {
            int i;

            for (i = 0; i < nalias; i++)
                print_alias(&aliases[i]);
        } else {
            char **a;

            for (a = argv + 1; *a; a++) {
                char *eq = strchr(*a, '=');

                if (eq) {
                    *eq = '\0';
                    if (set_alias(*a, eq + 1) < 0) {
                        fprintf(stderr, "alias: %s: cannot define\n", *a);
                        last_status = 1;
                    }
                    *eq = '=';
                } else {
                    int i = find_alias(*a);

                    if (i < 0) {
                        fprintf(stderr, "alias: %s: not found\n", *a);
                        last_status = 1;
                    } else {
                        print_alias(&aliases[i]);
                    }
                }
            }
        }
        break;
    case B_UNALIAS: /* unalias -a | name ...: remove aliases */
        last_status = 0;
        if (argv[1] && strcmp(argv[1], "-a") == 0) {
            nalias = 0;
        } else if (argv[1] == NULL) {
            fprintf(stderr, "unalias: usage: unalias -a | name ...\n");
            last_status = 1;
        } else {
            char **a;

            for (a = argv + 1; *a; a++)
                if (del_alias(*a) < 0) {
                    fprintf(stderr, "unalias: %s: not found\n", *a);
                    last_status = 1;
                }
        }
        break;
    case B_PATH: /* path [add|prepend|rm|set dir ...]: edit PATH portably */
        last_status = do_path(argv);
        break;
    case B_EVAL: /* eval arg ...: run the joined arguments as shell input */
        last_status = do_eval(argv);
        break;
    case B_DOT: /* . file: read and run a file in the current shell */
        last_status = do_source(argv);
        break;
    case B_EXEC: /* exec [command ...]: replace the shell with command */
        /*
         * With a command, hand the shell over to it: it never returns on a fork
         * platform, and a spawn platform runs it and exits with its status. With
         * no command, exec does nothing here; a redirection-only exec is applied
         * permanently by the N_REDIR executor before this runs.
         */
        if (argv[1] != NULL)
            do_exec(argv + 1);
        else
            last_status = 0;
        break;
    case B_COMMAND:
        /* `command NAME ...` is intercepted before here, in execute_tree, which
         * strips the word and runs the rest with no function lookup. Reaching
         * this case means a bare `command` with nothing to run: do nothing. */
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
    char **env = build_env();

    if (forked_flag) {
        port_child_exec(argv, env);	/* returns only on failure */
        perror(argv[0]);
        port_child_exit(127);
    }
    child = port_fork();
    if (child < 0) {
        perror("fork()");
    } else if (child == 0) {
        port_child_exec(argv, env);
        perror(argv[0]);
        port_child_exit(127);
    }
    free_env(env);			/* only the parent reaches here */
    return child;
}
#else
/*
 * Flush the shell's own buffered output before a spawned child writes to the
 * same descriptors. Builtins print through C stdio, whose buffer would drain
 * only at exit, after a child's direct writes to the inherited fd 1, so without
 * this a `printf; echo` would come out in the wrong order. jout is flushed too:
 * during an output capture it is a separate stream, and a child routed to the
 * same sink must not overtake the builtin output already written to it. The
 * fork model gets the same effect from the flush in port_fork.
 */
static void
flush_before_spawn(void)
{
    fflush(jout);
    fflush(stdout);
    fflush(stderr);
}
#endif

/*
 * do_exec - the command form of exec: hand the shell over to argv. With fork
 * the shell execs in place and returns only if that fails. Without fork there
 * is no process replacement, so the command is spawned and the shell exits with
 * its status, which matches the common use (exec as a script's last command).
 * On a failed exec a non-interactive shell exits with 127; an interactive one
 * reports the error and stays.
 */
#ifdef PORT_HAVE_FORK
static void
do_exec(char **argv)
{
    char **env = build_env();

    fflush(NULL);
    port_child_exec(argv, env);		/* returns only on failure */
    perror(argv[0]);
    free_env(env);
    last_status = 127;
    if (!terminal_mode)
        last_line = 1;
}
#else
static void
do_exec(char **argv)
{
    int fds[3] = { 0, 1, 2 };		/* inherit the shell's current fds */
    char **env = build_env();
    port_handle h;
    int ws = 0;

    flush_before_spawn();
    h = port_spawn(argv, fds, env);
    free_env(env);
    if (h <= 0) {
        perror(argv[0]);
        last_status = 127;
    } else {
        port_wait(h, &ws);
        last_status = port_ws_exited(ws)
            ? port_ws_code(ws) : 128 + port_ws_termsig(ws);
    }
    last_line = 1;			/* the shell has handed off; exit */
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
    case T_DLESS:
        default_fd = STDIN_FILENO;
        break;
    default:
        die("unsupported redirection");
        return -1;
    }
    return default_fd;
}
#endif

/*
 * heredoc_fd - stage a here-document body and return a descriptor open for
 * reading it. The body (expanded unless the delimiter was quoted) is written to
 * a temporary file, which is then opened for reading and removed: a child that
 * inherits or is handed the descriptor reads the body, and on a system that
 * cannot delete an open file the temporary lingers until it is closed or the
 * system clears it. A temporary file works on every process model, fork or
 * spawn, and never deadlocks the way a pipe would on a body larger than the
 * pipe buffer. Returns the read descriptor, or -1 after a message.
 */
static int
heredoc_fd(struct node *n)
{
    const char *body = n->redir.heredoc ? n->redir.heredoc : "";
    char *text = n->redir.heredoc_expand ? expand_heredoc(body) : (char *)body;
    char tmp[JSH_TMPMAX];
    int wfd, rfd, len = (int)strlen(text);

    if (!port_tmpname(tmp, sizeof tmp)) {
        fprintf(stderr, "jsh: cannot name a temporary file for <<\n");
        return -1;
    }
    wfd = port_open_write(tmp, 0);
    if (wfd < 0) {
        perror(tmp);
        return -1;
    }
    if (len > 0 && port_write(wfd, text, len) != len) {
        perror(tmp);
        port_close(wfd);
        port_remove(tmp);
        return -1;
    }
    port_close(wfd);
    rfd = port_open_read(tmp);
    if (rfd < 0)
        perror(tmp);
    port_remove(tmp);		/* unlinked now where the OS allows it */
    return rfd;
}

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
        *slot = n->redir.fd < 0 ? STDIN_FILENO : n->redir.fd;
        return heredoc_fd(n);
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
 * inherit the shell's descriptors. A platform without dup2 captures a builtin's
 * output through the port seam (see the N_REDIR case) rather than this.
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
    /* `command NAME ...` as a pipeline stage: drop the word so the real
     * command spawns, matching the N_CMD path. A bare `command` is left alone
     * for port_spawn to report. */
    while (eargv[0] && strcmp(eargv[0], "command") == 0 && eargv[1] != NULL)
        eargv++;
    {
        char **env = build_env();

        flush_before_spawn();
        h = port_spawn(eargv, fds, env);
        free_env(env);
    }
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
 * is_bare_exec - true if n is a redirect chain whose command is "exec" with no
 * command of its own, as in "exec > log". Such an exec applies its redirections
 * to the shell permanently rather than to one command.
 */
static int
is_bare_exec(struct node *n)
{
    while (n && n->type == N_REDIR)
        n = n->redir.cmd;
    return n && n->type == N_CMD && n->cmd.argc == 1 &&
        n->cmd.argv[0] && strcmp(n->cmd.argv[0], "exec") == 0;
}

/*
 * redir_captures_inproc - true if n sends an in-shell command's stdout to a
 * file: its own redirect is an output to stdout ('>' or '>>', with the default
 * or an explicit fd 1), and the command it wraps is a builtin or a function,
 * which runs in the shell's own process. Such a redirect is served by the port
 * capture seam on every platform, so the N_REDIR case handles it with one path
 * and no per-model code. An external command, a specific other fd, and an input
 * redirect are left to the process-model branches.
 */
static int
redir_captures_inproc(struct node *n)
{
    struct node *c;
    const char *name;

    if (n->redir.rtype != T_GREAT && n->redir.rtype != T_DGREAT)
        return 0;
    if (n->redir.fd >= 0 && n->redir.fd != STDOUT_FILENO)
        return 0;
    c = n->redir.cmd;
    while (c != NULL && c->type == N_REDIR)
        c = c->redir.cmd;
    if (c == NULL || c->type != N_CMD || c->cmd.argv[0] == NULL)
        return 0;
    name = c->cmd.argv[0];
    return lookup_builtin(name) >= 0 || findfunc(name) != NULL;
}

/*
 * exec_apply_permanent - apply the redirections of a bare exec to the shell
 * itself, so they stay in effect for the rest of the input. Returns 0, or 127
 * on an error already reported.
 */
#ifdef PORT_SELF_FD_REBIND
static int
exec_apply_permanent(struct node *n)
{
    while (n && n->type == N_REDIR) {
        if (do_redir(n))	/* dup2 onto the target, with no restore */
            return 127;
        n = n->redir.cmd;
    }
    return 0;
}
#else
static int
exec_apply_permanent(struct node *n)
{
    /*
     * No dup2: a permanent output redirect to stdout swaps the jout stream for
     * good through the port capture seam, which opens the file and (on an
     * fd-map model) routes a later spawned child's stdout to it too. The stream
     * is never ended, so the redirect stays for the rest of the input. Other
     * targets have no stream to retarget here.
     */
    while (n && n->type == N_REDIR) {
        if ((n->redir.rtype == T_GREAT || n->redir.rtype == T_DGREAT) &&
            (n->redir.fd < 0 || n->redir.fd == STDOUT_FILENO)) {
            FILE *f = port_cap_begin(n->redir.file,
                                     n->redir.rtype == T_DGREAT);

            if (f == NULL) {
                perror(n->redir.file);
                return 127;
            }
            jout = f;
        } else {
            fprintf(stderr,
                    "jsh: only '> file' exec redirection works here\n");
            return 127;
        }
        n = n->redir.cmd;
    }
    return 0;
}
#endif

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
        int nofunc = 0;

        /* substitute an alias for the command word before anything resolves it,
         * so an alias can name a builtin, a function or an external */
        if (nalias > 0)
            eargv = alias_expand(&eargc, eargv);

        /*
         * `command NAME ...` runs NAME as a builtin or external, never a shell
         * function, so the real command shows through a function of the same
         * name. Strip the word (and a repeated prefix) and mark the rest to skip
         * the function step below; a bare `command` with nothing after it falls
         * through to its own builtin case. The rest runs by the same paths as
         * any command, so a builtin still runs and an external still spawns.
         */
        while (eargv[0] && strcmp(eargv[0], "command") == 0 && eargv[1] != NULL) {
            eargv++;
            eargc--;
            nofunc = 1;
        }

        /*
         * `command -v NAME` reports how each name resolves rather than running
         * it: a path for an external, the name for a builtin or function. -V is
         * the verbose form. Both report and return without running anything.
         */
        if (nofunc && eargv[0] &&
            (strcmp(eargv[0], "-v") == 0 || strcmp(eargv[0], "-V") == 0)) {
            command_describe(eargv[0][1] == 'V', eargv + 1);
            return last_status;
        }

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
        if (!nofunc && eargv[0] && (f = findfunc(eargv[0])) != NULL) {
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
            char **env = build_env();

            flush_before_spawn();
            child = port_spawn(eargv, fds, env);
            free_env(env);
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
        /* Flush pending builtin output before a redirect rebinds fd 1 (or swaps
         * jout), so earlier output lands on the real stdout, not the target. */
        fflush(jout);
        /* "exec > file" with no command applies the redirect to the shell for
         * good, rather than to one command: do that and stop. */
        if (is_bare_exec(n))
            return last_status = exec_apply_permanent(n);
        /*
         * A builtin or function with its stdout sent to a file runs in the
         * shell with that output captured through the port seam -- the one
         * redirect path every platform shares. The port rebinds fd 1 where it
         * can (so a command the body spawns is captured too) or swaps the
         * output stream where it has no dup2. Other redirects fall to the
         * process-model branches below.
         */
        if (!forked_flag && redir_captures_inproc(n)) {
            FILE *save = jout;
            FILE *cap = port_cap_begin(n->redir.file,
                                       n->redir.rtype == T_DGREAT);

            if (cap == NULL) {
                perror(n->redir.file);
                return last_status = 127;
            }
            jout = cap;
            rc = execute_tree(n->redir.cmd, 0);
            fflush(jout);	/* push the in-process output to the capture */
            jout = save;
            port_cap_end(cap, NULL);
            return last_status = rc;
        }
#ifdef PORT_HAVE_FORK
        if (!forked_flag && is_special_builtin(n)) {
            /* a builtin runs in the shell: save the fd, redirect, run, restore */
            int target = n->redir.fd < 0 ?
                redir_default_fd(n->redir.rtype) : n->redir.fd;
            int saved = port_dup(target);

            if (do_redir(n)) return 127;
            rc = execute_tree(n->redir.cmd, 0);
            fflush(jout);	/* push an in-process builtin's output to the file */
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
            fflush(jout);	/* push an in-process builtin's output to the file */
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
         * command. A builtin or function sending its stdout to a file was
         * handled by the capture seam above; a builtin or function reaching
         * here has an input or non-stdout redirect that this model, lacking
         * dup2, cannot apply to an in-shell command, so run it unredirected
         * rather than truncate the target as a side effect.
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
            {
                char **env = build_env();

                flush_before_spawn();
                h = port_spawn(eargv, fds, env);
                free_env(env);
            }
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
