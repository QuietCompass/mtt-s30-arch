/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <sys/wait.h>
#include "kwin_idle_fence.h"

static int count_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    while (readdir(dir))
        count++;
    closedir(dir);
    return count;
}

int main(int argc, char **argv)
{
    int count = count_fds();
    assert(kwin_signalled_sync(-1) == -1);
    int invalid = open("/dev/null", O_RDONLY | O_CLOEXEC);
    assert(invalid >= 0);
    assert(kwin_signalled_sync(invalid) == -1);
    close(invalid);
    /* The build environment need not grant access to the optional device. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        program_invocation_short_name = "chrome";
        assert(kwin_completed_fence_locked() == -1);
        assert(count_fds() == count);
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(count_fds() == count);
    puts("PASS invalid descriptors and non-KWin exclusion");
    if (argc != 2 || strcmp(argv[1], "--device"))
        return 0;

    for (int i = 0; i < 8; ++i) {
        int dma = kwin_idle_page();
        assert(dma >= 0 && fcntl(dma, F_GETFD) == FD_CLOEXEC);
        for (int j = 0; j < 32; ++j) {
            int sync_fd = kwin_signalled_sync(dma);
            assert(sync_fd >= 0);
            close(sync_fd);
        }
        close(dma);
        assert(count_fds() == count);
    }
    program_invocation_short_name = "kwin_wayland";
    for (int i = 0; i < 256; ++i) {
        int fd = kwin_completed_fence_locked();
        assert(fd >= 0);
        close(fd);
        assert(count_fds() == count + 1); /* one cached idle page */
    }
    puts("PASS 512 signalled sync files, constant fd count");
    return 0;
}
