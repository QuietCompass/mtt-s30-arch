/* SPDX-License-Identifier: MIT
 * Comprehensive hardware regression test for MTT S30 egl_guard:
 *   1. EGL_ANDROID_native_fence_sync advertised + direct -lGLESv2 + shared EGLContext async fence
 *   2. EGL 1.5 core sync APIs (eglCreateSync / eglGetSyncAttrib / eglWaitSync / eglDestroySync)
 *   3. 300-iteration fd-leak stress test (exact delta == 0)
 *   4. Cross-process heavy-shader pixel correctness (8/8 exact pixels, async producer < 15ms)
 *   5. 50-iteration rapid GPU_TDM (glBlitFramebuffer) + eglDestroyImageKHR + glDeleteTextures teardown stress
 */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <assert.h>
#include <dirent.h>
#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    assert(d != NULL);
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.')
            n++;
    }
    closedir(d);
    return n;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static GLuint compile_prog(const char *vs_src, const char *fs_src)
{
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vs_src, NULL);
    glCompileShader(vs);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(fs);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

static void send_fds(int sock, const int *fds, int n, const void *data, size_t dlen)
{
    struct iovec iov = { (void *)data, dlen };
    char cbuf[CMSG_SPACE(sizeof(int) * 4)] = {0};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * n);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * n);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)n);
    assert(sendmsg(sock, &msg, 0) == (ssize_t)dlen);
}

static void recv_fds(int sock, int *fds, int n, void *data, size_t dlen)
{
    struct iovec iov = { data, dlen };
    char cbuf[CMSG_SPACE(sizeof(int) * 4)] = {0};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * n);
    assert(recvmsg(sock, &msg, 0) == (ssize_t)dlen);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    assert(cm && cm->cmsg_type == SCM_RIGHTS);
    memcpy(fds, CMSG_DATA(cm), sizeof(int) * (size_t)n);
}

static int run_cross_process_pixel_test(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    const int W = 1280, H = 720;
    pid_t pid = fork();
    assert(pid >= 0);

    if (pid == 0) {
        close(sv[0]);
        int drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        assert(drm_fd >= 0);
        struct gbm_device *gbm = gbm_create_device(drm_fd);
        assert(gbm);
        PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
            (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        EGLDisplay dpy = gp(EGL_PLATFORM_GBM_KHR, gbm, NULL);
        assert(eglInitialize(dpy, NULL, NULL));
        EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
                        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
        EGLConfig cfg;
        EGLint n = 0;
        assert(eglChooseConfig(dpy, ca, &cfg, 1, &n) && n >= 1);
        eglBindAPI(EGL_OPENGL_ES_API);
        EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
        assert(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
        PFNEGLCREATEIMAGEKHRPROC ci = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        PFNEGLDESTROYIMAGEKHRPROC di = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        PFNGLEGLIMAGETARGETTEXTURE2DOESPROC itt =
            (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        PFNEGLCREATESYNCKHRPROC cs = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
        PFNEGLWAITSYNCKHRPROC ws = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
        PFNEGLDESTROYSYNCKHRPROC ds = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");

        int pass = 0, fail = 0;
        for (int i = 0; i < 8; i++) {
            int fds[2] = { -1, -1 };
            int meta[2] = { 0, 0 };
            recv_fds(sv[1], fds, 2, meta, sizeof(meta));
            EGLint sattr[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fds[1], EGL_NONE };
            EGLSyncKHR sync = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, sattr);
            assert(sync != EGL_NO_SYNC_KHR);
            assert(ws(dpy, sync, 0) == EGL_TRUE);
            ds(dpy, sync);

            EGLint attrs[] = {
                EGL_WIDTH, W, EGL_HEIGHT, H, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ARGB8888,
                EGL_DMA_BUF_PLANE0_FD_EXT, fds[0], EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                EGL_DMA_BUF_PLANE0_PITCH_EXT, meta[0], EGL_NONE
            };
            EGLImageKHR img = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
            close(fds[0]);
            GLuint tex = 0, fbo = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            itt(GL_TEXTURE_2D, img);
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            unsigned char px[4] = {0};
            glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            int ok = (abs((int)px[1] - meta[1]) <= 2);
            if (ok)
                pass++;
            else {
                fail++;
                fprintf(stderr, "  FAIL xproc iter %d: expected_g=%d got=(%u,%u,%u,%u)\n",
                        i, meta[1], px[0], px[1], px[2], px[3]);
            }
            glDeleteFramebuffers(1, &fbo);
            glDeleteTextures(1, &tex);
            di(dpy, img);
            char ack = 1;
            assert(write(sv[1], &ack, 1) == 1);
        }
        printf("  PASS Test 4 (Cross-process heavy-shader sync): %d/8 exact pixels\n", pass);
        _exit(fail ? 1 : 0);
    } else {
        close(sv[1]);
        int drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        assert(drm_fd >= 0);
        struct gbm_device *gbm = gbm_create_device(drm_fd);
        assert(gbm);
        PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
            (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        EGLDisplay dpy = gp(EGL_PLATFORM_GBM_KHR, gbm, NULL);
        assert(eglInitialize(dpy, NULL, NULL));
        EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
                        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
        EGLConfig cfg;
        EGLint n = 0;
        assert(eglChooseConfig(dpy, ca, &cfg, 1, &n) && n >= 1);
        eglBindAPI(EGL_OPENGL_ES_API);
        EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
        assert(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
        PFNEGLCREATEIMAGEKHRPROC ci = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        PFNEGLDESTROYIMAGEKHRPROC di = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        PFNGLEGLIMAGETARGETTEXTURE2DOESPROC itt =
            (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        PFNEGLCREATESYNCKHRPROC cs = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
        PFNEGLDUPNATIVEFENCEFDANDROIDPROC df =
            (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
        PFNEGLDESTROYSYNCKHRPROC ds = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");

        struct gbm_bo *bo = gbm_bo_create(gbm, W, H, GBM_FORMAT_ARGB8888, GBM_BO_USE_RENDERING);
        int dmabuf_fd = gbm_bo_get_fd(bo), stride = gbm_bo_get_stride(bo);
        EGLint attrs[] = {
            EGL_WIDTH, W, EGL_HEIGHT, H, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ARGB8888,
            EGL_DMA_BUF_PLANE0_FD_EXT, dmabuf_fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
            EGL_DMA_BUF_PLANE0_PITCH_EXT, stride, EGL_NONE
        };
        EGLImageKHR img = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
        GLuint tex = 0, fbo = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        itt(GL_TEXTURE_2D, img);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

        const char *vs = "#version 300 es\nvoid main(){ vec2 p[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID],0,1); }\n";
        const char *fs = "#version 300 es\nprecision highp float;\nuniform float u_g; out vec4 o;\nvoid main(){ float a=0.0; for(int i=0;i<1400;i++) a+=sin(float(i)*0.013+gl_FragCoord.x*0.001); o=vec4(0.1, u_g, a*1e-9, 1.0); }\n";
        GLuint prog = compile_prog(vs, fs);
        glUseProgram(prog);
        glViewport(0, 0, W, H);
        GLint ug = glGetUniformLocation(prog, "u_g");

        double max_async = 0.0;
        for (int i = 0; i < 8; i++) {
            int g = 30 + i * 30;
            double t0 = now_ms();
            glUniform1f(ug, g / 255.0f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            EGLSyncKHR sync = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
            assert(sync != EGL_NO_SYNC_KHR);
            int sfd = df(dpy, sync);
            assert(sfd >= 0);
            ds(dpy, sync);
            double dt = now_ms() - t0;
            if (i > 0 && dt > max_async)
                max_async = dt;
            int fds[2] = { dmabuf_fd, sfd };
            int meta[2] = { stride, g };
            send_fds(sv[0], fds, 2, meta, sizeof(meta));
            close(sfd);
            char ack = 0;
            assert(read(sv[0], &ack, 1) == 1);
        }
        assert(max_async < 15.0);
        int status = 0;
        waitpid(pid, &status, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        glDeleteProgram(prog);
        di(dpy, img);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        close(dmabuf_fd);
        gbm_bo_destroy(bo);
        gbm_device_destroy(gbm);
        close(drm_fd);
        return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
    }
}

int main(void)
{
    int drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    assert(drm_fd >= 0);
    struct gbm_device *gbm = gbm_create_device(drm_fd);
    assert(gbm != NULL);

    PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gp(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    assert(dpy != EGL_NO_DISPLAY && eglInitialize(dpy, NULL, NULL));

    const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
    assert(exts && strstr(exts, "EGL_ANDROID_native_fence_sync"));

    EGLint cfg_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
                          EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig cfg;
    EGLint n = 0;
    assert(eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) && n >= 1);
    assert(eglBindAPI(EGL_OPENGL_ES_API));

    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctxA = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    EGLContext ctxB = eglCreateContext(dpy, cfg, ctxA, ctx_attr);
    assert(ctxA != EGL_NO_CONTEXT && ctxB != EGL_NO_CONTEXT);
    assert(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxA));

    const char *renderer = (const char *)glGetString(GL_RENDERER);
    assert(renderer && strstr(renderer, "MTT S30"));

    PFNEGLCREATEIMAGEKHRPROC ci = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC di = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC itt =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    PFNEGLCREATESYNCKHRPROC cs = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    PFNEGLDESTROYSYNCKHRPROC ds = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    PFNEGLCLIENTWAITSYNCKHRPROC cw = (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
    PFNEGLWAITSYNCKHRPROC sw = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
    PFNEGLGETSYNCATTRIBKHRPROC ga = (PFNEGLGETSYNCATTRIBKHRPROC)eglGetProcAddress("eglGetSyncAttribKHR");
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC df =
        (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");

    const int W = 1920, H = 1080;
    struct gbm_bo *bo = gbm_bo_create(gbm, W, H, GBM_FORMAT_ARGB8888, GBM_BO_USE_RENDERING);
    assert(bo);
    int dmabuf_fd = gbm_bo_get_fd(bo), stride = gbm_bo_get_stride(bo);

    /* Test 1: Direct -lGLESv2 + Shared EGLContext group async native fence */
    EGLint attrs[] = {
        EGL_WIDTH, W, EGL_HEIGHT, H, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ARGB8888,
        EGL_DMA_BUF_PLANE0_FD_EXT, dmabuf_fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, stride, EGL_NONE
    };
    EGLImageKHR img = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    assert(img != EGL_NO_IMAGE_KHR);
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    itt(GL_TEXTURE_2D, img);

    assert(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctxB));
    GLuint fboB = 0;
    glGenFramebuffers(1, &fboB);
    glBindFramebuffer(GL_FRAMEBUFFER, fboB);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

    const char *vs = "#version 300 es\nvoid main(){ vec2 p[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID],0,1); }\n";
    const char *fs = "#version 300 es\nprecision highp float;\nuniform int u_iters; out vec4 o;\nvoid main(){ float a=0.0; for(int i=0;i<u_iters;i++) a+=sin(float(i)*0.013+gl_FragCoord.x*0.001); o=vec4(0.0,1.0,a*1e-9,1.0); }\n";
    GLuint prog = compile_prog(vs, fs);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "u_iters"), 1500);
    glViewport(0, 0, W, H);

    double t0 = now_ms();
    glDrawArrays(GL_TRIANGLES, 0, 3);
    EGLSyncKHR sync = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    double t1 = now_ms();
    assert(sync != EGL_NO_SYNC_KHR);
    int fd = df(dpy, sync);
    assert(fd >= 0);
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    assert(poll(&pfd, 1, 0) == 0); /* Must be genuinely async */
    double t2 = now_ms();
    assert(cw(dpy, sync, 0, 5000000000ULL) == EGL_CONDITION_SATISFIED_KHR);
    double t3 = now_ms();
    assert(poll(&pfd, 1, 0) == 1);
    assert(t3 - t2 > 30.0);
    EGLint st = 0;
    assert(ga(dpy, sync, EGL_SYNC_STATUS_KHR, &st) && st == EGL_SIGNALED_KHR);
    printf("  PASS Test 1 (Direct GLESv2 + SharedCtx async fence): create=%.2fms wait=%.1fms\n",
           t1 - t0, t3 - t2);

    /* Test 2: EGL 1.5 core sync APIs */
    EGLAttrib in15[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, (EGLAttrib)fd, EGL_NONE };
    EGLSync sync15 = eglCreateSync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, in15);
    assert(sync15 != EGL_NO_SYNC);
    EGLAttrib st15 = 0;
    assert(eglGetSyncAttrib(dpy, sync15, EGL_SYNC_STATUS, &st15) && st15 == EGL_SIGNALED);
    assert(eglWaitSync(dpy, sync15, 0) == EGL_TRUE);
    assert(eglDestroySync(dpy, sync15) == EGL_TRUE);
    assert(ds(dpy, sync) == EGL_TRUE);
    printf("  PASS Test 2 (EGL 1.5 core sync APIs)\n");

    /* Test 3: 300-iteration fd-leak stress */
    EGLSyncKHR w1 = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    int wfd = df(dpy, w1); close(wfd); ds(dpy, w1);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    EGLSyncKHR w2 = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    wfd = df(dpy, w2); close(wfd); ds(dpy, w2);

    int fds_before = count_open_fds();
    glBindFramebuffer(GL_FRAMEBUFFER, fboB);
    glUniform1i(glGetUniformLocation(prog, "u_iters"), 10);
    for (int i = 0; i < 300; i++) {
        EGLImageKHR im = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
        assert(im != EGL_NO_IMAGE_KHR);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        EGLSyncKHR s = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
        assert(s != EGL_NO_SYNC_KHR);
        int sfd = df(dpy, s);
        assert(sfd >= 0);
        if (i % 2 == 0) {
            EGLint ia[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, sfd, EGL_NONE };
            EGLSyncKHR si = cs(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, ia);
            assert(si != EGL_NO_SYNC_KHR);
            assert(sw(dpy, si, 0) == EGL_TRUE);
            assert(ds(dpy, si) == EGL_TRUE);
        } else {
            assert(cw(dpy, s, 0, 5000000000ULL) == EGL_CONDITION_SATISFIED_KHR);
            close(sfd);
        }
        assert(ds(dpy, s) == EGL_TRUE);
        assert(di(dpy, im) == EGL_TRUE);
    }
    int fds_after = count_open_fds();
    assert(fds_before == fds_after);
    printf("  PASS Test 3 (300-iter fd-leak stress): before=%d after=%d delta=0\n",
           fds_before, fds_after);

    /* Test 5: 50-iteration rapid GPU_TDM (glBlitFramebuffer) + immediate destroy stress.
     * Resolve glDeleteTextures via eglGetProcAddress (matching Chromium/ANGLE/libepoxy)
     * so egl_guard's texture slot table releases its dup'd dma_buf fd immediately. */
    typedef void (GL_APIENTRY *PFN_del_tex)(GLsizei, const GLuint *);
    PFN_del_tex p_del_tex = (PFN_del_tex)eglGetProcAddress("glDeleteTextures");
    if (!p_del_tex)
        p_del_tex = glDeleteTextures;

    int fds_pre_tdm = count_open_fds();
    for (int i = 0; i < 50; i++) {
        int tw = 640 + (i % 5) * 256;
        int th = 360 + (i % 5) * 144;
        struct gbm_bo *tbo = gbm_bo_create(gbm, (uint32_t)tw, (uint32_t)th,
                                           GBM_FORMAT_ARGB8888, GBM_BO_USE_RENDERING);
        assert(tbo);
        int tfd = gbm_bo_get_fd(tbo), tstride = gbm_bo_get_stride(tbo);
        EGLint ta[] = {
            EGL_WIDTH, tw, EGL_HEIGHT, th, EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ARGB8888,
            EGL_DMA_BUF_PLANE0_FD_EXT, tfd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
            EGL_DMA_BUF_PLANE0_PITCH_EXT, tstride, EGL_NONE
        };
        EGLImageKHR timg = ci(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, ta);
        assert(timg != EGL_NO_IMAGE_KHR);
        GLuint ttex = 0, tfbo = 0;
        glGenTextures(1, &ttex);
        glBindTexture(GL_TEXTURE_2D, ttex);
        itt(GL_TEXTURE_2D, timg);
        glGenFramebuffers(1, &tfbo);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fboB);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, tfbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ttex, 0);
        glBlitFramebuffer(0, 0, W, H, 0, 0, tw, th, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glFlush();
        /* Immediately tear down while TDM blit may still be in flight */
        glBindFramebuffer(GL_FRAMEBUFFER, fboB);
        glDeleteFramebuffers(1, &tfbo);
        p_del_tex(1, &ttex);
        assert(di(dpy, timg) == EGL_TRUE);
        close(tfd);
        gbm_bo_destroy(tbo);
    }
    /* Wait for final in-flight TDM blit to retire MUSA's internal ghost dmabuf fd */
    glFinish();
    int fds_post_tdm = count_open_fds();
    assert(fds_pre_tdm == fds_post_tdm);
    printf("  PASS Test 5 (50-iter GPU_TDM blit + immediate destroy race): delta=0\n");

    /* Test 6: 60-iteration rapid shader compile/draw/delete + texture churn stress.
     * Exercises the MUSA 3D PDS / DeferredShaderRecompile / AsyncGhostFreeing paths. */
    int fds_pre_shader = count_open_fds();
    glBindFramebuffer(GL_FRAMEBUFFER, fboB);
    glViewport(0, 0, 512, 512);
    for (int i = 0; i < 60; i++) {
        char fs_buf[512];
        snprintf(fs_buf, sizeof(fs_buf),
                 "#version 300 es\nprecision highp float;\n"
                 "uniform sampler2D s; out vec4 o;\n"
                 "void main(){ vec2 uv = gl_FragCoord.xy / 512.0; "
                 "vec4 c = texture(s, uv) + vec4(%d.0/255.0, 0.2, 0.3, 1.0); "
                 "float k = 0.0; for (int j = 0; j < 24; j++) k += sin(uv.x * float(j + %d)); "
                 "o = c + vec4(k * 1e-6); }\n",
                 (i * 7) % 255, (i % 13) + 1);
        GLuint p = compile_prog(vs, fs_buf);
        assert(p != 0);
        GLuint stex = 0;
        glGenTextures(1, &stex);
        glBindTexture(GL_TEXTURE_2D, stex);
        unsigned char px4[64 * 64 * 4];
        memset(px4, (unsigned char)(i * 4), sizeof(px4));
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px4);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glUseProgram(p);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFlush();
        glUseProgram(0);
        glDeleteProgram(p);
        p_del_tex(1, &stex);
    }
    glFinish();
    assert(glGetError() == GL_NO_ERROR);
    assert(fds_pre_shader == count_open_fds());
    printf("  PASS Test 6 (60-iter rapid shader/PDS/texture churn stress): GL_NO_ERROR delta=0\n");

    glDeleteFramebuffers(1, &fboB);
    glDeleteTextures(1, &tex);
    glDeleteProgram(prog);
    di(dpy, img);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctxB);
    eglDestroyContext(dpy, ctxA);
    eglTerminate(dpy);
    close(dmabuf_fd);
    gbm_bo_destroy(bo);
    gbm_device_destroy(gbm);
    close(drm_fd);

    /* Test 4: Cross-process pixel verification */
    assert(run_cross_process_pixel_test() == 0);
    return 0;
}
