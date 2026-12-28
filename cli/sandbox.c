////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2026 David Bryant.                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// sandbox.c

// This module lets the command-line programs give up, on Linux, everything
// they don't need before they parse a file, so that a bug in the parsing or
// decoding code can't be used to get at the rest of the system. Files are
// restricted with Landlock (Linux 5.13+), and sockets and running other
// programs with a seccomp filter.
// It's a second line of defense, so anything that the kernel does not support
// (or does not allow, like in some containers) is silently skipped. It's only
// included when enabled with --enable-sandbox or WAVPACK_ENABLE_SANDBOX.
//
// Landlock rules on a directory include everything below it, so when writing
// files a compromised program could still reach the files in (and below) the
// output directory. When verifying, displaying information or writing to
// stdout there's no output directory and nothing can be written.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE     // for O_PATH
#endif

#include "sandbox.h"

#ifdef HAVE_SANDBOX

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#ifdef ENABLE_THREADS
#include <pthread.h>
#endif

// The kernel headers aren't always installed (on Alpine Linux, for example).
#ifdef __has_include
#if !__has_include(<linux/seccomp.h>)
#define NO_SECCOMP
#endif
#endif

#ifndef NO_SECCOMP
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#endif

// These are from linux/landlock.h, which might be older than the kernel that
// we end up running on.

#define LL_GET_VERSION      1       // landlock_create_ruleset() flag
#define LL_PATH_BENEATH     1       // landlock_add_rule() type

#define LL_FS_WRITE_FILE    (1ULL << 1)
#define LL_FS_READ_FILE     (1ULL << 2)
#define LL_FS_REMOVE_FILE   (1ULL << 5)
#define LL_FS_MAKE_REG      (1ULL << 8)
#define LL_FS_TRUNCATE      (1ULL << 14)
#define LL_FS_IOCTL_DEV     (1ULL << 15)

#define LL_FILE_ACCESS (LL_FS_READ_FILE | LL_FS_WRITE_FILE | LL_FS_TRUNCATE | LL_FS_IOCTL_DEV)
#define LL_OUTPUT_ACCESS (LL_FILE_ACCESS | LL_FS_MAKE_REG | LL_FS_REMOVE_FILE)

struct ll_ruleset_attr {
    uint64_t handled_access_fs;
    uint64_t handled_access_net;
    uint64_t scoped;
};

struct ll_path_beneath_attr {
    uint64_t allowed_access;
    int32_t parent_fd;
} __attribute__ ((packed));

static uint64_t handled_access_fs;
static int ruleset_fd = -2;         // -2 = not created yet, -1 = not available

// Create the (still empty) ruleset if that hasn't been done yet, and return
// FALSE if Landlock is not available. Everything that the kernel's version of
// Landlock is able to restrict is restricted.

static int create_ruleset (void)
{
    struct ll_ruleset_attr attr;
    int version;

    if (ruleset_fd != -2)
        return ruleset_fd != -1;

    ruleset_fd = -1;
    version = (int) syscall (SYS_landlock_create_ruleset, NULL, 0, LL_GET_VERSION);

    if (version < 1)
        return 0;

    memset (&attr, 0, sizeof (attr));
    attr.handled_access_fs = (1ULL << 13) - 1;                          // all the version 1 accesses
    if (version >= 2) attr.handled_access_fs |= 1ULL << 13;             // move to another directory
    if (version >= 3) attr.handled_access_fs |= LL_FS_TRUNCATE;
    if (version >= 4) attr.handled_access_net |= 3;                     // TCP bind and connect
    if (version >= 5) attr.handled_access_fs |= LL_FS_IOCTL_DEV;
    if (version >= 6) attr.scoped = 3;                                  // abstract UNIX sockets and signals

    handled_access_fs = attr.handled_access_fs;
    ruleset_fd = (int) syscall (SYS_landlock_create_ruleset, &attr, version >= 6 ? sizeof (attr) :
        version >= 4 ? offsetof (struct ll_ruleset_attr, scoped) : sizeof (attr.handled_access_fs), 0);

    if (ruleset_fd >= 0)
        fcntl (ruleset_fd, F_SETFD, FD_CLOEXEC);
    else
        ruleset_fd = -1;

    return ruleset_fd != -1;
}

// If a rule can't be added then the program would not be able to use one of its
// own files, so in that case continue without Landlock.

static void discard_ruleset (void)
{
    close (ruleset_fd);
    ruleset_fd = -1;
}

// Allow the specified access to a file, or to a directory with everything in
// it. Something that can't be opened is ignored here because the program will
// report that itself when it tries to use it.

static void allow_path (const char *path, uint64_t access)
{
    struct ll_path_beneath_attr rule;
    struct stat statbuf;
    int fd;

    if (!create_ruleset ())
        return;

    if ((fd = open (path, O_PATH | O_CLOEXEC)) < 0) {
        if (errno == EMFILE || errno == ENFILE || errno == ENOMEM)
            discard_ruleset ();

        return;
    }

    if (!fstat (fd, &statbuf)) {
        if (!S_ISDIR (statbuf.st_mode))
            access &= LL_FILE_ACCESS;
        else if (!(access & (LL_FS_MAKE_REG | LL_FS_REMOVE_FILE))) {
            close (fd);     // a file was replaced with a directory since the caller checked
            return;
        }

        rule.allowed_access = access & handled_access_fs;
        rule.parent_fd = fd;

        // EBADFD is returned for pipes and such, which are not restricted anyway
        if (syscall (SYS_landlock_add_rule, ruleset_fd, LL_PATH_BENEATH, &rule, 0) && errno != EBADFD)
            discard_ruleset ();
    }

    close (fd);
}

// Return the directory part of a filename, to be freed by the caller.

static char *directory_of (const char *filename)
{
    const char *slash = strrchr (filename, '/');
    char *directory;

    if (!slash)
        return strdup (".");

    directory = strdup (filename);

    if (directory)
        directory [slash - filename + 1] = '\0';

    return directory;
}

static void allow_directory_of (const char *filename, uint64_t access)
{
    char *directory = directory_of (filename);

    if (directory) {
        allow_path (directory, access);
        free (directory);
    }
}

// Returns FALSE if this is not a file that we can read. Nothing will be written
// for it then, so the caller should not allow access to a directory for its
// output (for "dir/sub" that would be everything in "dir").

int sandbox_allow_input (const char *filename)
{
    struct stat statbuf;

    if (stat (filename, &statbuf) || S_ISDIR (statbuf.st_mode) ||
        faccessat (AT_FDCWD, filename, R_OK, AT_EACCESS))
        return 0;

    allow_path (filename, LL_FS_READ_FILE);
    return 1;
}

void sandbox_allow_delete (const char *filename)
{
    allow_directory_of (filename, LL_FS_REMOVE_FILE);
}

// Writing to a link that points to a file that does not exist creates that
// file, so in that case its directory is needed.

static void allow_link_target (const char *filename)
{
    char *name = strdup (filename), *directory, *target, link [4096];
    struct stat statbuf;
    int i;

    for (i = 0; name && i < 40 && lstat (name, &statbuf) == 0 && S_ISLNK (statbuf.st_mode); ++i) {
        ssize_t len = readlink (name, link, sizeof (link) - 1);

        directory = directory_of (name);
        target = len > 0 && directory ? malloc (strlen (directory) + len + 2) : NULL;

        if (target) {
            link [len] = '\0';
            strcpy (target, link [0] == '/' ? "" : directory);
            strcat (target, link [0] == '/' ? "" : "/");
            strcat (target, link);
        }

        free (directory);
        free (name);
        name = target;
    }

    if (name && i)
        allow_directory_of (name, LL_OUTPUT_ACCESS);

    free (name);
}

// An existing output file gets its own rule because it might be a link to a
// file in some other directory. If it's a device (like /dev/null) then the
// rest of that directory is none of our business.

void sandbox_allow_output (const char *filename)
{
    struct stat statbuf;

    if (stat (filename, &statbuf))
        allow_link_target (filename);
    else if (!S_ISDIR (statbuf.st_mode)) {
        allow_path (filename, LL_FILE_ACCESS);

        if (!lstat (filename, &statbuf) && !S_ISREG (statbuf.st_mode) && !S_ISLNK (statbuf.st_mode))
            return;
    }

    allow_directory_of (filename, LL_OUTPUT_ACCESS);
}

// Make a list of the links in a directory. The list is kept because usually
// many files go to the same directory.

static char *links_directory, **links;
static int num_links;

static void find_links (const char *directory)
{
    struct dirent *entry;
    struct stat statbuf;
    DIR *dir;

    if (links_directory && !strcmp (links_directory, directory))
        return;

    while (num_links)
        free (links [--num_links]);

    free (links_directory);
    links_directory = strdup (directory);

    if ((dir = opendir (directory)) == NULL)
        return;

    while ((entry = readdir (dir)) != NULL)
        if (!fstatat (dirfd (dir), entry->d_name, &statbuf, AT_SYMLINK_NOFOLLOW) && S_ISLNK (statbuf.st_mode)) {
            char **new_links = realloc (links, (num_links + 1) * sizeof (*links));

            if (!new_links)
                break;

            links = new_links;

            if ((links [num_links] = strdup (entry->d_name)) != NULL)
                num_links++;
        }

    closedir (dir);
}

// This is for when the extension comes from the file being unpacked, so here
// we have to check the directory for possible links.

void sandbox_allow_output_base (const char *filename)
{
    char *directory = directory_of (filename);
    const char *slash = strrchr (filename, '/'), *base = slash ? slash + 1 : filename;
    size_t base_len = strlen (base);
    struct stat statbuf;
    int i;

    if (!directory)
        return;

    allow_path (directory, LL_OUTPUT_ACCESS);
    find_links (directory);

    for (i = 0; i < num_links; ++i)
        if (!strncmp (links [i], base, base_len) && links [i] [base_len] == '.') {
            char *link = malloc (strlen (directory) + strlen (links [i]) + 2);

            if (link) {
                strcpy (link, directory);
                strcat (link, "/");
                strcat (link, links [i]);

                if (stat (link, &statbuf))
                    allow_link_target (link);
                else if (!S_ISDIR (statbuf.st_mode))
                    allow_path (link, LL_FILE_ACCESS);

                free (link);
            }
        }

    free (directory);
}

// Landlock can't restrict all kinds of sockets (which kinds depends on its
// version), and local sockets would be a way to have some other process do
// things for us, so make sure that no sockets can be created. Because io_uring
// can create sockets without the system call, that's not available either.
//
// Other things that Landlock doesn't cover are running a program from an anonymous
// file (memfd), truncate() before version 3, and typing a command into the terminal
// with an ioctl. This is only included for the most common architectures.

#if defined(NO_SECCOMP)
// only Landlock is used
#elif defined(__x86_64__) && !defined(__ILP32__)
#define SECCOMP_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__) && !defined(__ILP32__) && !defined(__AARCH64EB__)
#define SECCOMP_ARCH AUDIT_ARCH_AARCH64
#endif

static void block_syscalls (void)
{
#ifdef SECCOMP_ARCH
    struct sock_filter filter [] = {
        BPF_STMT (BPF_LD | BPF_W | BPF_ABS, offsetof (struct seccomp_data, arch)),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SECCOMP_ARCH, 0, 13),              // 32-bit system calls
        BPF_STMT (BPF_LD | BPF_W | BPF_ABS, offsetof (struct seccomp_data, nr)),
        BPF_JUMP (BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 11, 0),                // x32 system calls
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 10, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_socketpair, 9, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_setup, 8, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_execve, 7, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_execveat, 6, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_truncate, 5, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, SYS_ioctl, 0, 3),
        BPF_STMT (BPF_LD | BPF_W | BPF_ABS, offsetof (struct seccomp_data, args [1])),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, TIOCSTI, 2, 0),
        BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, TIOCLINUX, 1, 0),
        BPF_STMT (BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT (BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES)
    };
    struct sock_fprog program;

    program.len = sizeof (filter) / sizeof (filter [0]);
    program.filter = filter;
    prctl (PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0, 0);
#endif
}

// With glibc the first call of pthread_exit() loads a library, and that's not
// possible any more when the worker threads get there, so do it now.

#ifdef ENABLE_THREADS

static void *exit_thread (void *param)
{
    pthread_exit (param);
    return NULL;
}

#endif

// Apply the restrictions. This can't be undone, and threads only get them if
// they're created later.

void sandbox_enter (void)
{
    struct stat statbuf;
#ifdef ENABLE_THREADS
    pthread_t thread;
#endif

    // fakeroot (used to build packages) might open a socket for the first stat
    // call and then keep it, so make sure that this has happened by now

    fstat (STDIN_FILENO, &statbuf);

#ifdef ENABLE_THREADS
    if (!pthread_create (&thread, NULL, exit_thread, NULL))
        pthread_join (thread, NULL);
#endif

    if (!prctl (PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) {
        if (create_ruleset ())
            syscall (SYS_landlock_restrict_self, ruleset_fd, 0);

        block_syscalls ();
    }

    if (ruleset_fd >= 0)
        close (ruleset_fd);

    ruleset_fd = -1;
}

#else

typedef int sandbox_not_available;      // an empty source file is not valid C

#endif
