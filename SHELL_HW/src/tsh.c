/* 
 * tsh - A tiny shell program with job control
 * 
 * <Put your name and login ID here>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <getopt.h>
#include <limits.h>

/* Misc manifest constants */
#define MAXLINE    1024   /* max line size */
#define MAXARGS     128   /* max args on a command line */
#define MAXJOBS      16   /* max jobs at any point in time */
#define MAXJID    1<<16   /* max job ID */

/* Job states */
#define UNDEF 0 /* undefined */
#define FG 1    /* running in foreground */
#define BG 2    /* running in background */
#define ST 3    /* stopped */

/* 
 * Jobs states: FG (foreground), BG (background), ST (stopped)
 * Job state transitions and enabling actions:
 *     FG -> ST  : ctrl-z
 *     ST -> FG  : fg command
 *     ST -> BG  : bg command
 *     BG -> FG  : fg command
 * At most 1 job can be in the FG state.
 */

/* Global variables */
extern char **environ;      /* defined in libc */
char prompt[] = "tsh> ";    /* command line prompt (DO NOT CHANGE) */
int verbose = 0;            /* if true, print additional output */
int nextjid = 1;            /* next job ID to allocate */
char sbuf[MAXLINE];         /* for composing sprintf messages */

struct job_t {              /* The job struct */
    pid_t pid;              /* job PID */
    int jid;                /* job ID [1, 2, ...] */
    int state;              /* UNDEF, BG, FG, or ST */
    char cmdline[MAXLINE];  /* command line */
    int term_sig;
};
struct job_t jobs[MAXJOBS]; /* The job list */

#define MAXPROCS (MAXJOBS * MAXARGS)
struct process_t {
    pid_t pid;
    pid_t pgid;
    int active;
    int stopped;
};

struct process_t processes[MAXPROCS];

struct stage_t {
    char *argv[MAXARGS];
    char *input_file;
    char *output_file;
    int append;
};

/* End global variables */


/* Function prototypes */

/* Here are the functions that you will implement */
void eval(char *cmdline);
int builtin_cmd(char **argv);
void do_bgfg(char **argv);
void waitfg(pid_t pid);

void sigchld_handler(int sig);
void sigtstp_handler(int sig);
void sigint_handler(int sig);

/* Here are helper routines that we've provided for you */
int parseline(const char *cmdline, char **argv); 
void sigquit_handler(int sig);

void clearjob(struct job_t *job);
void initjobs(struct job_t *jobs);
int maxjid(struct job_t *jobs); 
int addjob(struct job_t *jobs, pid_t pid, int state, char *cmdline);
int deletejob(struct job_t *jobs, pid_t pid); 
pid_t fgpid(struct job_t *jobs);
struct job_t *getjobpid(struct job_t *jobs, pid_t pid);
struct job_t *getjobjid(struct job_t *jobs, int jid); 
int pid2jid(pid_t pid); 
void listjobs(struct job_t *jobs);

void usage(void);
void unix_error(char *msg);
void app_error(char *msg);
typedef void handler_t(int);
handler_t *Signal(int signum, handler_t *handler);

int is_op(const char *s);
int parse_stages(char **tokens, struct stage_t *stages);
struct process_t *getprocess(pid_t pid);
int addprocess(pid_t pid, pid_t pgid);
int count_active(pid_t pgid);
int all_stopped(pid_t pgid);
static size_t append_int(char *buf, size_t pos, int value);
static void signal_job_message(int jid, pid_t pgid, const char *description, int sig);

/*
 * main - The shell's main routine 
 */
int main(int argc, char **argv) 
{
    char c;
    char cmdline[MAXLINE];
    int emit_prompt = 1; /* emit prompt (default) */

    /* Redirect stderr to stdout (so that driver will get all output
     * on the pipe connected to stdout) */
    dup2(1, 2);

    /* Parse the command line */
    while ((c = getopt(argc, argv, "hvp")) != EOF) {
        switch (c) {
        case 'h':             /* print help message */
            usage();
	    break;
        case 'v':             /* emit additional diagnostic info */
            verbose = 1;
	    break;
        case 'p':             /* don't print a prompt */
            emit_prompt = 0;  /* handy for automatic testing */
	    break;
	default:
            usage();
	}
    }

    /* Install the signal handlers */

    /* These are the ones you will need to implement */
    Signal(SIGINT,  sigint_handler);   /* ctrl-c */
    Signal(SIGTSTP, sigtstp_handler);  /* ctrl-z */
    Signal(SIGCHLD, sigchld_handler);  /* Terminated or stopped child */

    /* This one provides a clean way to kill the shell */
    Signal(SIGQUIT, sigquit_handler); 

    /* Initialize the job list */
    initjobs(jobs);

    /* Execute the shell's read/eval loop */
    while (1) {

	/* Read command line */
	if (emit_prompt) {
	    printf("%s", prompt);
	    fflush(stdout);
	}
	if ((fgets(cmdline, MAXLINE, stdin) == NULL) && ferror(stdin))
	    app_error("fgets error");
	if (feof(stdin)) { /* End of file (ctrl-d) */
	    fflush(stdout);
	    exit(0);
	}

	/* Evaluate the command line */
	eval(cmdline);
	fflush(stdout);
	fflush(stdout);
    } 

    exit(0); /* control never reaches here */
}


  
/* 
 * eval - Evaluate the command line that the user has just typed in
 * 
 * If the user has requested a built-in command (quit, jobs, bg or fg)
 * then execute it immediately. Otherwise, fork a child process and
 * run the job in the context of the child. If the job is running in
 * the foreground, wait for it to terminate and then return.  Note:
 * each child process must have a unique process group ID so that our
 * background children don't receive SIGINT (SIGTSTP) from the kernel
 * when we type ctrl-c (ctrl-z) at the keyboard.
 *
 * External commands must also support file redirection and pipes:
 *   < infile      stdin from infile
 *   > outfile     stdout to outfile, truncated (create if needed)
 *   >> outfile    stdout appended to outfile (create if needed)
 *   cmd1 | cmd2   stdout of cmd1 is stdin of cmd2; further stages allowed
 * Operators are separate tokens. Strip them from argv before execve.
 * Apply open/dup2 and pipe/dup2 in the child, not the parent. A pipeline
 * is one job in one process group: wait until every stage has exited,
 * and forward signals to the whole group. File redirection on a stage
 * overrides that stage's pipe end.
*/
void eval(char *cmdline) 
{
    char *tokens[MAXARGS];
    struct stage_t stages[MAXARGS];

    int bg;

    sigset_t mask, prev;


    bg = parseline(cmdline, tokens);
    if (bg < 0) return;
    if (!tokens[0]) return;

    int stagen = parse_stages(tokens, stages);

    if (stagen < 0) return;
    if (stagen == 1 && builtin_cmd(stages[0].argv)) return;

    pid_t pgid = 0;
    int prev_read = -1;
    int pipefd[2] = {-1, -1};

    int pipest[2] = {-1, -1}; // start pipe

    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);

    if (sigprocmask(SIG_BLOCK, &mask, &prev) < 0) unix_error("sigprocmask error");
    if (pipe(pipest) < 0) { perror("pipe"); goto pf_fail; }

    for (int i = 0; i < stagen; ++i) {
        pipefd[0] = -1;
        pipefd[1] = -1;

        if (i < stagen - 1) 
            if (pipe(pipefd) < 0) { perror("pipe"); goto pf_fail; }

        pid_t pid = fork();
        if (pid < 0) { perror("fork"); goto pf_fail; }
        if (!pid) {
            sigprocmask(SIG_SETMASK, &prev, NULL);
            if (!pgid) pgid = getpid();

            if (setpgid(0, pgid) < 0) { perror("setpgid"); _exit(1); }

            close(pipest[1]);
            char d;
            while (read(pipest[0], &d, 1) < 0) { 
                if (errno == EINTR) continue;
                perror("read");
                _exit(1);
            }
            close(pipest[0]);

            if (prev_read != -1) 
                if (dup2(prev_read, STDIN_FILENO) < 0) { perror("dup2"); _exit(1); }
            if (i < stagen - 1) 
                if (dup2(pipefd[1], STDOUT_FILENO) < 0) { perror("dup2"); _exit(1); }
            if (prev_read != -1) close(prev_read);
            if (i < stagen - 1) { close(pipefd[0]); close(pipefd[1]); }

            struct stage_t *s = &stages[i];

            if (s->input_file) { // input
                int fd = open(s->input_file, O_RDONLY);

                if (fd < 0) { dprintf(STDERR_FILENO, "%s: %s\n", s->input_file, strerror(errno)); _exit(1); }
                if (dup2(fd, STDIN_FILENO) < 0) { perror("dup2"); _exit(1); }

                close(fd);
            }

            
            if (s->output_file) { // output
                int flags = O_WRONLY | O_CREAT;
                flags |= s->append ? O_APPEND : O_TRUNC;

                int fd = open(s->output_file, flags, 0644);

                if (fd < 0) { dprintf(STDERR_FILENO, "%s: %s\n", s->output_file, strerror(errno)); _exit(1); }

                if (dup2(fd,STDOUT_FILENO) < 0) { perror("dup2"); _exit(1); }

                close(fd);
            }

            execve(s->argv[0], s->argv, environ);

            dprintf(STDERR_FILENO, "%s: Command not found\n",s->argv[0]);
            _exit(1);
        }
        if (pid) {
            if (!pgid) pgid = pid;
            if (!addprocess(pid, pgid)) {
                fprintf(stderr, "Too many processes\n");

                kill(pid, SIGKILL);

                while (waitpid(pid, NULL, 0) < 0) {
                    if (errno == EINTR) continue;
                    if (errno != ECHILD) perror("waitpid");
                    break;
                }
                goto pf_fail;
            }
            if (setpgid(pid, pgid) < 0) {
                int olderr = errno;
                if (getpgid(pid) != pgid) { errno = olderr; perror("setpgid"); goto pf_fail; }
            }

        }
        if (prev_read != -1) { close(prev_read); prev_read = -1; }

        if (i < stagen - 1) { close(pipefd[1]); prev_read = pipefd[0]; pipefd[0] = pipefd[1] = -1;}

        else prev_read = -1;
    }

    if (!addjob(jobs, pgid, bg ? BG : FG, cmdline)) goto pf_fail;

    close(pipest[0]);
    pipest[0] = -1;
    close(pipest[1]);
    pipest[1] = -1;

    if (bg) printf("[%d] (%d) %s", pid2jid(pgid), pgid, cmdline);

    sigprocmask(SIG_SETMASK, &prev, NULL);

    if (!bg) waitfg(pgid);

    return;

pf_fail:
    if (pipest[0] != -1) close(pipest[0]);
    if (pipest[1] != -1) close(pipest[1]);

    if (prev_read != -1) close(prev_read);

    if (pipefd[0] != -1) close(pipefd[0]);
    if (pipefd[1] != -1) close(pipefd[1]);

    if (pgid > 0) kill(-pgid, SIGKILL);

    for (int i = 0; i < MAXPROCS; ++i) if (processes[i].active && processes[i].pgid == pgid) kill(processes[i].pid, SIGKILL);

    for (int i = 0; i < MAXPROCS; ++i) {
        if (processes[i].active && processes[i].pgid == pgid) {
            pid_t child = processes[i].pid;

            while (waitpid(child, NULL, 0) < 0) {
                if (errno == EINTR) continue;
                if (errno != ECHILD) perror("waitpid");
                break;
            }

            processes[i].active = 0;
            processes[i].stopped = 0;
        }
    }

    sigprocmask(SIG_SETMASK, &prev, NULL);
    return;

}

/* 
 * parseline - Parse the command line and build the argv array.
 * 
 * Characters enclosed in single quotes are treated as a single
 * argument.  Return true if the user has requested a BG job, false if
 * the user has requested a FG job.  
 */
int parseline(const char *cmdline, char **argv) 
{
    static char array[MAXLINE]; /* holds local copy of command line */
    char *buf = array;          /* ptr that traverses command line */
    char *delim;                /* points to first space delimiter */
    int argc;                   /* number of args */
    int bg;                     /* background job? */

    strcpy(buf, cmdline);
    buf[strlen(buf)-1] = ' ';  /* replace trailing '\n' with space */
    while (*buf && (*buf == ' ')) /* ignore leading spaces */
	buf++;

    /* Build the argv list */
    argc = 0;
    if (*buf == '\'') {
	buf++;
	delim = strchr(buf, '\'');
    }
    else {
	delim = strchr(buf, ' ');
    }

    while (delim) {
        if (argc>=MAXARGS-1) {printf("Too many arguments\n");argv[0]=NULL;return -1;}
	argv[argc++] = buf;
	*delim = '\0';
	buf = delim + 1;
	while (*buf && (*buf == ' ')) /* ignore spaces */
	       buf++;

	if (*buf == '\'') {
	    buf++;
	    delim = strchr(buf, '\'');
	}
	else {
	    delim = strchr(buf, ' ');
	}
    }
    argv[argc] = NULL;
    
    if (argc == 0)  /* ignore blank line */
	return 1;

    /* should the job run in the background? */
    if ((bg = (*argv[argc-1] == '&')) != 0) {
	argv[--argc] = NULL;
    }
    return bg;
}

/* 
 * builtin_cmd - If the user has typed a built-in command then execute
 *    it immediately.  
 */
int builtin_cmd(char **argv) 
{
    if (!argv[0]) return 1;
    if (!strcmp(argv[0], "quit")) exit(0);
    if (!strcmp(argv[0], "jobs")) { listjobs(jobs); return 1; }
    if (!(strcmp(argv[0], "bg") && strcmp(argv[0], "fg"))) { 
        do_bgfg(argv);
        return 1;
    }

    return 0;     /* not a builtin command */
}

/* 
 * do_bgfg - Execute the builtin bg and fg commands
 */
void do_bgfg(char **argv) 
{
    struct job_t *job = NULL;
    char *arg = argv[1];
    char *endptr;
    long id;

    sigset_t mask, prev;
    pid_t pid;
    int jid;
    int oldstate;

    if (!arg) { printf("%s command requires PID or %%jobid argument\n", argv[0]); return; }

    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, &prev);

    if (arg[0] == '%') {
        id = strtol(arg + 1, &endptr, 10); 
        if (arg[1] == '\0' || *endptr != '\0' || id <=0 || id >= MAXJID) goto bgfg_err;

        job = getjobjid(jobs, (int)id);
    } 
    else if (isdigit((unsigned char)arg[0])) {
        id = strtol(arg, &endptr, 10); 
        if (*endptr != '\0' || id <= 0 || id > INT_MAX) goto bgfg_err;

        job = getjobpid(jobs, (pid_t)id);
    }
    else goto bgfg_err;

    if (!job) {
        if (arg[0] == '%')
            printf("%s: No such job\n", arg);
        else
            printf("(%ld): No such process\n", id);

        sigprocmask(SIG_SETMASK, &prev, NULL);
        return;
    }

    pid = job->pid;
    jid = job->jid;
    oldstate = job->state;

    int is_bg = !strcmp(argv[0], "bg");
    job-> state = is_bg ? BG : FG;
    if (kill(-pid, SIGCONT) < 0) {
        job->state = oldstate;
        perror("kill");
        sigprocmask(SIG_SETMASK, &prev, NULL);
        return;
    }
        
    for (int i = 0; i < MAXPROCS; ++i) 
        if (processes[i].active && processes[i].pgid == pid) processes[i].stopped = 0;

    if (is_bg) printf("[%d] (%d) %s", jid, pid, job->cmdline);
    
    sigprocmask(SIG_SETMASK, &prev, NULL);

    if (!is_bg) waitfg(pid);

    return;
bgfg_err:
    printf("%s: argument must be a PID or %%jobid\n", argv[0]);
    sigprocmask(SIG_SETMASK, &prev, NULL);
    return;

}

/* 
 * waitfg - Block until process pid is no longer the foreground process
 */
void waitfg(pid_t pid)
{
    sigset_t mask, prev;

    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);

    sigprocmask(SIG_BLOCK, &mask, &prev);

    while (fgpid(jobs) == pid) sigsuspend(&prev);

    sigprocmask(SIG_SETMASK, &prev, NULL);

    return;
}

/*****************
 * Signal handlers
 *****************/

/* 
 * sigchld_handler - The kernel sends a SIGCHLD to the shell whenever
 *     a child job terminates (becomes a zombie), or stops because it
 *     received a SIGSTOP or SIGTSTP signal. The handler reaps all
 *     available zombie children, but doesn't wait for any other
 *     currently running children to terminate.  
 */
void sigchld_handler(int sig) 
{
    int olderrno = errno;
    int status;
    pid_t pid;

    sigset_t mask, prev;

    sigfillset(&mask);

    while (1) {
        pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        
        if (!pid) break;

        if (pid < 0) { 
            if (errno == EINTR) 
                continue; 
            break; 
        }

        sigprocmask(SIG_BLOCK, &mask, &prev);

        struct process_t *proc = getprocess(pid);
        if (!proc) { sigprocmask(SIG_SETMASK, &prev, NULL); continue; }

        pid_t pgid = proc->pgid;
        struct job_t *job = getjobpid(jobs, pgid);

        if (WIFEXITED(status)) proc->active = 0;

        else if (WIFSIGNALED(status)) {
            proc->active = 0; 
            if (job && !job->term_sig) job->term_sig = WTERMSIG(status);
        } else if (WIFSTOPPED(status)) {
            proc->stopped = 1; 
            if (job && job->state != ST && all_stopped(pgid)) {
                job->state = ST; 
                signal_job_message(job->jid, pgid, "stopped by signal ", WSTOPSIG(status));
            }
        } else if (WIFCONTINUED(status)) proc->stopped = 0;

        if (job && !count_active(pgid)) {
            if (job->term_sig) signal_job_message(job->jid, pgid, "terminated by signal ", job->term_sig); 

            deletejob(jobs, pgid);
        }

        sigprocmask(SIG_SETMASK, &prev, NULL);
    }
    errno = olderrno;
}

/* 
 * sigint_handler - The kernel sends a SIGINT to the shell whenver the
 *    user types ctrl-c at the keyboard.  Catch it and send it along
 *    to the foreground job.  
 */
void sigint_handler(int sig) 
{
    int olderrno = errno;
    pid_t pid = fgpid(jobs);

    if (pid > 0) kill(-pid, SIGINT);

    errno = olderrno;
}

/*
 * sigtstp_handler - The kernel sends a SIGTSTP to the shell whenever
 *     the user types ctrl-z at the keyboard. Catch it and suspend the
 *     foreground job by sending it a SIGTSTP.  
 */
void sigtstp_handler(int sig) 
{
    int olderrno = errno;
    pid_t pid = fgpid(jobs);
    if (pid > 0) kill(-pid, SIGTSTP);
    errno = olderrno;
}

/*********************
 * End signal handlers
 *********************/

/***********************************************
 * Helper routines that manipulate the job list
 **********************************************/

/* clearjob - Clear the entries in a job struct */
void clearjob(struct job_t *job) {
    job->pid = 0;
    job->jid = 0;
    job->state = UNDEF;
    job->cmdline[0] = '\0';
    job->term_sig = 0;
}

/* initjobs - Initialize the job list */
void initjobs(struct job_t *jobs) {
    int i;

    for (i = 0; i < MAXJOBS; i++)
	clearjob(&jobs[i]);
}

/* maxjid - Returns largest allocated job ID */
int maxjid(struct job_t *jobs) 
{
    int i, max=0;

    for (i = 0; i < MAXJOBS; i++)
	if (jobs[i].jid > max)
	    max = jobs[i].jid;
    return max;
}

/* addjob - Add a job to the job list */
int addjob(struct job_t *jobs, pid_t pid, int state, char *cmdline) 
{
    int i;
    
    if (pid < 1)
	return 0;

    for (i = 0; i < MAXJOBS; i++) {
	if (jobs[i].pid == 0) {
	    jobs[i].pid = pid;
	    jobs[i].state = state;
	    jobs[i].jid = nextjid++;
	    if (nextjid > MAXJOBS)
		nextjid = 1;
	    strcpy(jobs[i].cmdline, cmdline);
  	    if(verbose){
	        printf("Added job [%d] %d %s\n", jobs[i].jid, jobs[i].pid, jobs[i].cmdline);
            }
            return 1;
	}
    }
    printf("Tried to create too many jobs\n");
    return 0;
}

/* deletejob - Delete a job whose PID=pid from the job list */
int deletejob(struct job_t *jobs, pid_t pid) 
{
    int i;

    if (pid < 1)
	return 0;

    for (i = 0; i < MAXJOBS; i++) {
	if (jobs[i].pid == pid) {
	    clearjob(&jobs[i]);
	    nextjid = maxjid(jobs)+1;
	    return 1;
	}
    }
    return 0;
}

/* fgpid - Return PID of current foreground job, 0 if no such job */
pid_t fgpid(struct job_t *jobs) {
    int i;

    for (i = 0; i < MAXJOBS; i++)
	if (jobs[i].state == FG)
	    return jobs[i].pid;
    return 0;
}

/* getjobpid  - Find a job (by PID) on the job list */
struct job_t *getjobpid(struct job_t *jobs, pid_t pid) {
    int i;

    if (pid < 1)
	return NULL;
    for (i = 0; i < MAXJOBS; i++)
	if (jobs[i].pid == pid)
	    return &jobs[i];
    return NULL;
}

/* getjobjid  - Find a job (by JID) on the job list */
struct job_t *getjobjid(struct job_t *jobs, int jid) 
{
    int i;

    if (jid < 1)
	return NULL;
    for (i = 0; i < MAXJOBS; i++)
	if (jobs[i].jid == jid)
	    return &jobs[i];
    return NULL;
}

/* pid2jid - Map process ID to job ID */
int pid2jid(pid_t pid) 
{
    int i;

    if (pid < 1)
	return 0;
    for (i = 0; i < MAXJOBS; i++)
	if (jobs[i].pid == pid) {
            return jobs[i].jid;
        }
    return 0;
}

/* listjobs - Print the job list */
void listjobs(struct job_t *jobs) 
{
    int i;
    
    for (i = 0; i < MAXJOBS; i++) {
	if (jobs[i].pid != 0) {
	    printf("[%d] (%d) ", jobs[i].jid, jobs[i].pid);
	    switch (jobs[i].state) {
		case BG: 
		    printf("Running ");
		    break;
		case FG: 
		    printf("Foreground ");
		    break;
		case ST: 
		    printf("Stopped ");
		    break;
	    default:
		    printf("listjobs: Internal error: job[%d].state=%d ", 
			   i, jobs[i].state);
	    }
	    printf("%s", jobs[i].cmdline);
	}
    }
}
/******************************
 * end job list helper routines
 ******************************/


/***********************
 * Other helper routines
 ***********************/

/*
 * usage - print a help message
 */
void usage(void) 
{
    printf("Usage: shell [-hvp]\n");
    printf("   -h   print this message\n");
    printf("   -v   print additional diagnostic information\n");
    printf("   -p   do not emit a command prompt\n");
    exit(1);
}

/*
 * unix_error - unix-style error routine
 */
void unix_error(char *msg)
{
    fprintf(stdout, "%s: %s\n", msg, strerror(errno));
    exit(1);
}

/*
 * app_error - application-style error routine
 */
void app_error(char *msg)
{
    fprintf(stdout, "%s\n", msg);
    exit(1);
}

/*
 * Signal - wrapper for the sigaction function
 */
handler_t *Signal(int signum, handler_t *handler) 
{
    struct sigaction action, old_action;

    action.sa_handler = handler;  
    sigemptyset(&action.sa_mask); /* block sigs of type being handled */
    action.sa_flags = SA_RESTART; /* restart syscalls if possible */

    if (sigaction(signum, &action, &old_action) < 0)
	unix_error("Signal error");
    return (old_action.sa_handler);
}

/*
 * sigquit_handler - The driver program can gracefully terminate the
 *    child shell by sending it a SIGQUIT signal.
 */
void sigquit_handler(int sig) 
{
    static const char msg[] = "Terminating after receipt of SIGQUIT signal\n";

    (void)!write(STDOUT_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
}

// check if passed string is a pipe or redirection operator
int is_op(const char *s) {
    return !strcmp(s, "|") || !strcmp(s, "<") || !strcmp(s, ">") || !strcmp(s, ">>");
}

// parse the stages, facilitates file piping
int parse_stages(char **tokens, struct stage_t *stages) {
    int stage = 0;
    int argc = 0;

    memset(stages, 0, sizeof(struct stage_t)*MAXARGS);
    for (int i = 0; tokens[i]; ++i) {
        char *token = tokens[i];
        if (!strcmp(token, "|")) {
            if (!argc) { printf("Invalid pipeline\n"); return -1; }
            stages[stage].argv[argc] = NULL;

            stage++;
            argc = 0;

            if (stage >= MAXARGS) { printf("Invalid pipeline\n"); return -1; }

        } else if (!strcmp(token, "<")) {
            if (!tokens[i + 1] || is_op(tokens[i + 1])) { printf("Missing input filename\n"); return -1; }

            stages[stage].input_file = tokens[++i];
        } else if (!(strcmp(token, ">") && strcmp(token, ">>"))) {
            int append = !strcmp(token, ">>");
            if (!tokens[i + 1] || is_op(tokens[i + 1])) { printf("Missing output filename\n"); return -1; }

            stages[stage].output_file = tokens[++i];
            stages[stage].append = append;
        } else {
            if (argc >= MAXARGS - 1) { printf("Too many arguments\n"); return -1; }

            stages[stage].argv[argc++] = token;
        }
    }
    if (!argc) { printf("Invalid pipeline\n"); return -1; }

    stages[stage].argv[argc] = NULL;

    return stage + 1;
}

struct process_t *getprocess(pid_t pid) {
    for (int i = 0; i < MAXPROCS; ++i) if (processes[i].active && processes[i].pid == pid) return &processes[i];
    return NULL;
}

int addprocess(pid_t pid, pid_t pgid) {
    for (int i = 0; i < MAXPROCS; ++i) {
        if (!processes[i].active) {
            processes[i].pid = pid;
            processes[i].pgid = pgid;
            processes[i].active = 1;
            processes[i].stopped = 0;
            return 1;
        }
    }
    return 0;
} 
int count_active(pid_t pgid) {
    int count = 0;

    for (int i = 0; i < MAXPROCS; i++) {
        if (processes[i].active &&
            processes[i].pgid == pgid) {
            count++;
        }
    }

    return count;
}
int all_stopped(pid_t pgid) { 
    int found = 0;
    for (int i = 0; i < MAXPROCS; ++i) {
        if (processes[i].active && processes[i].pgid == pgid) { 
            found = 1; 
            if(!processes[i].stopped) return 0;
        }
    }
    return found;
}

// for prints in handlers
static size_t append_int(char *buf, size_t pos, int value) {
    char digits[32];
    size_t n = 0;
    unsigned int v = (unsigned int)value;

    do {
        digits[n++] = '0' + (v % 10);
        v /= 10;
    } while (v);

    while (n > 0)
        buf[pos++] = digits[--n];

    return pos;
}
static void signal_job_message(int jid, pid_t pgid, const char *description, int sig) {
    char buf[128];
    size_t pos = 0;

    const char *p = "Job [";
    while (*p) buf[pos++] = *p++;
    pos = append_int(buf, pos, jid);

    p = "] (";
    while (*p) buf[pos++] = *p++;
    pos = append_int(buf, pos, (int)pgid);

    p = ") ";
    while (*p) buf[pos++] = *p++;

    p = description;
    while (*p) buf[pos++] = *p++;

    pos = append_int(buf, pos, sig);

    buf[pos++] = '\n';

    // ! void cast to make compiler shut up
    (void)!write(STDOUT_FILENO, buf, pos);
}
