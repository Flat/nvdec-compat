#include "vdpau.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { TRACE_FRAMES = 16 };

static int wait_child(pid_t pid)
{
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
        return 125;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static int capture_report(const char *path, int (*report)(void *), void *context)
{
    pid_t pid = fork();
    if (pid < 0)
        return 125;
    if (!pid) {
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0)
            _exit(125);
        close(fd);
        int rc = report(context);
        _exit(fflush(stdout) ? 125 : rc);
    }
    return wait_child(pid);
}

static int capture_decode(const char *input, const char *preload, const char *rm_path,
                          const char *client_path, const char *nvdec_path)
{
    pid_t pid = fork();
    if (pid < 0)
        return 125;
    if (!pid) {
        int fd = open(client_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0 || dup2(fd, STDOUT_FILENO) < 0)
            _exit(125);
        close(fd);
        if (setenv("LD_PRELOAD", preload, 1) || setenv("RMTRACE_OUT", rm_path, 1) ||
            setenv("RMTRACE_NVDEC", nvdec_path, 1) || setenv("VDPAU_DRIVER", "nvidia", 1))
            _exit(125);
        const struct rlimit core = {0};
        if (setrlimit(RLIMIT_CORE, &core))
            _exit(125);
        char frames[16];
        snprintf(frames, sizeof frames, "%u", TRACE_FRAMES);
        execlp("ffmpeg", "ffmpeg", "-nostdin", "-loglevel", "verbose", "-xerror", "-abort_on", "empty_output",
               "-hwaccel", "vdpau", "-hwaccel_output_format", "vdpau", "-i", input,
               "-map", "0:v:0", "-an", "-sn", "-dn", "-frames:v", frames,
               "-c:v", "wrapped_avframe", "-pix_fmt", "+vdpau", "-f", "null", "-",
               (char *)NULL);
        perror("exec ffmpeg");
        _exit(127);
    }
    return wait_child(pid);
}

static int pack_archive(int output, const char *directory)
{
    pid_t pid = fork();
    if (pid < 0)
        return 125;
    if (!pid) {
        if (dup2(output, STDOUT_FILENO) < 0)
            _exit(125);
        execlp("tar", "tar", "-czf", "-", "-C", directory,
               "report.txt", "rmtrace.log", "vdpau.log", "nvdec.log", "capture.txt", (char *)NULL);
        perror("exec tar");
        _exit(127);
    }
    return wait_child(pid);
}

static void print_report(const char *path)
{
    FILE *report = fopen(path, "r");
    if (!report)
        return;
    char line[1024];
    while (fgets(line, sizeof line, report))
        fputs(line, stdout);
    fclose(report);
}

static void count_nvdec_records(const char *path, unsigned *submissions, unsigned *pictures)
{
    FILE *log = fopen(path, "r");
    if (!log)
        return;
    char line[256];
    while (fgets(line, sizeof line, log)) {
        unsigned long long va;
        size_t bytes;
        if (!strncmp(line, "submission=", sizeof "submission=" - 1))
            ++*submissions;
        else if (sscanf(line, " picture setup va=%llx bytes=%zu", &va, &bytes) == 2 && bytes)
            ++*pictures;
    }
    fclose(log);
}

int trace_vdpau(const char *input, const char *archive, int (*report)(void *), void *context)
{
    char *local_input = realpath(input, NULL);
    if (!local_input) {
        perror("open trace input");
        return 1;
    }
    char *executable = realpath("/proc/self/exe", NULL);
    if (!executable) {
        perror("locate compatibility executable");
        free(local_input);
        return 1;
    }
    *strrchr(executable, '/') = '\0';
    char *preload = NULL;
    if (asprintf(&preload, "%s/rmtrace.so", executable) < 0 || access(preload, R_OK)) {
        fprintf(stderr, "Cannot read rmtrace.so beside the compatibility executable\n");
        free(preload);
        free(executable);
        free(local_input);
        return 1;
    }
    free(executable);

    char directory[] = "/tmp/nvdec-vdpau.XXXXXX";
    if (!mkdtemp(directory)) {
        perror("create trace directory");
        free(preload);
        free(local_input);
        return 1;
    }
    char report_path[sizeof directory + 16], rm_path[sizeof directory + 16];
    char client_path[sizeof directory + 16], metadata_path[sizeof directory + 16];
    char nvdec_path[sizeof directory + 16];
    snprintf(report_path, sizeof report_path, "%s/report.txt", directory);
    snprintf(rm_path, sizeof rm_path, "%s/rmtrace.log", directory);
    snprintf(client_path, sizeof client_path, "%s/vdpau.log", directory);
    snprintf(nvdec_path, sizeof nvdec_path, "%s/nvdec.log", directory);
    snprintf(metadata_path, sizeof metadata_path, "%s/capture.txt", directory);

    int result = 1;
    int output = open(archive, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (output < 0) {
        perror("create trace archive");
        goto done;
    }
    /* Ensure the log member exists even when FFmpeg fails before the tracer loads. */
    int log = open(rm_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (log < 0) {
        perror("create RM trace log");
        goto archive_done;
    }
    close(log);
    log = open(nvdec_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (log < 0) {
        perror("create NVDEC trace log");
        goto archive_done;
    }
    close(log);
    fflush(stdout);
    int report_rc = capture_report(report_path, report, context);
    int decode_rc = capture_decode(local_input, preload, rm_path, client_path, nvdec_path);
    struct stat trace_info;
    off_t rm_bytes = stat(rm_path, &trace_info) ? -1 : trace_info.st_size;
    off_t nvdec_bytes = stat(nvdec_path, &trace_info) ? -1 : trace_info.st_size;
    unsigned submissions = 0, pictures = 0;
    count_nvdec_records(nvdec_path, &submissions, &pictures);
    FILE *metadata = fopen(metadata_path, "w");
    if (!metadata) {
        perror("create trace metadata");
        goto archive_done;
    }
    fprintf(metadata, "client=ffmpeg VDPAU_DRIVER=nvidia max_frames=%u\n"
            "inventory_exit=%d vdpau_exit=%d rm_log_bytes=%lld nvdec_log_bytes=%lld\n"
            "pushbuffers=%u picture_setups=%u\n",
            TRACE_FRAMES, report_rc, decode_rc, (long long)rm_bytes, (long long)nvdec_bytes, submissions, pictures);
    if (fclose(metadata)) {
        perror("write trace metadata");
        goto archive_done;
    }
    print_report(report_path);
    if (pack_archive(output, directory)) {
        fprintf(stderr, "Could not package the VDPAU trace\n");
        goto archive_done;
    }
    if (close(output)) {
        perror("close trace archive");
        output = -1;
        goto archive_done;
    }
    output = -1;
    result = report_rc || decode_rc || rm_bytes <= 0 || !submissions || !pictures;
    printf("VDPAU trace %s (client exit=%d, pushbuffers=%u, picture setups=%u) %s\n",
           result ? "INCOMPLETE" : "PASS", decode_rc, submissions, pictures, archive);
    goto done;

archive_done:
    if (output >= 0)
        close(output);
    unlink(archive);
done:
    unlink(report_path);
    unlink(rm_path);
    unlink(client_path);
    unlink(nvdec_path);
    unlink(metadata_path);
    rmdir(directory);
    free(preload);
    free(local_input);
    return result;
}
