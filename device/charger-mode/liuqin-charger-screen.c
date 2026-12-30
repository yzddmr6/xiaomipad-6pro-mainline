// SPDX-License-Identifier: GPL-2.0-only
/*
 * Charging status on the connected DSI panel; no persistent files.
 *
 * SIGUSR1: blank backlight + disable DRM CRTC (powers down all 5 panel rails & DSI PHYs).
 * SIGUSR2: redraw latest status + re-enable DRM CRTC + restore dim backlight.
 * SIGTERM/SIGINT: cleanly blank backlight + disable DRM CRTC before exit.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <drm.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/inotify.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "font-8x16.h"

static unsigned char *pixels;
static unsigned width, height, stride;
static uint32_t active_crtc, active_fb, active_conn;
static drmModeModeInfo active_mode;
static bool panel_blanked;

static volatile sig_atomic_t sig_blank;
static volatile sig_atomic_t sig_wake;
static volatile sig_atomic_t sig_quit;

static void on_sigusr1(int s) { (void)s; sig_blank = 1; }
static void on_sigusr2(int s) { (void)s; sig_wake = 1; }
static void on_sigterm(int s) { (void)s; sig_quit = 1; }

static int write_sysfs_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t len = (ssize_t)strlen(val);
    ssize_t w = write(fd, val, (size_t)len);
    close(fd);
    return (w == len) ? 0 : -1;
}

static void backlight_off(void)
{
    const char *bl = getenv("LIUQIN_CHARGER_BACKLIGHT");
    char p[256];
    if (!bl || !*bl) bl = "/sys/class/backlight/ktz8866-backlight";
    snprintf(p, sizeof(p), "%s/bl_power", bl);
    write_sysfs_str(p, "4\n");
    snprintf(p, sizeof(p), "%s/brightness", bl);
    write_sysfs_str(p, "0\n");
}

static void backlight_on(void)
{
    const char *bl = getenv("LIUQIN_CHARGER_BACKLIGHT");
    char p[256], buf[32];
    long max_b = 2047;
    if (!bl || !*bl) bl = "/sys/class/backlight/ktz8866-backlight";
    snprintf(p, sizeof(p), "%s/max_brightness", bl);
    FILE *f = fopen(p, "r");
    if (f) {
        if (fgets(buf, sizeof(buf), f)) {
            long v = strtol(buf, NULL, 10);
            if (v > 0) max_b = v;
        }
        fclose(f);
    }
    long level = max_b / 20;
    if (level < 1) level = 1;
    snprintf(buf, sizeof(buf), "%ld\n", level);
    snprintf(p, sizeof(p), "%s/brightness", bl);
    write_sysfs_str(p, buf);
    snprintf(p, sizeof(p), "%s/bl_power", bl);
    write_sysfs_str(p, "0\n");
}

static void pixel(unsigned x, unsigned y, unsigned r, unsigned g, unsigned b)
{
    if (x >= width || y >= height) return;
    uint32_t *p = (uint32_t *)(pixels + y * stride + x * 4);
    *p = (r << 16) | (g << 8) | b;
}

static void rect(unsigned x, unsigned y, unsigned w, unsigned h,
                 unsigned r, unsigned g, unsigned b)
{
    for (unsigned j = y; j < y + h && j < height; j++)
        for (unsigned i = x; i < x + w && i < width; i++) pixel(i,j,r,g,b);
}

static void text(unsigned y, const char *s, unsigned scale,
                 unsigned r, unsigned g, unsigned b)
{
    unsigned size = strlen(s) * 8 * scale;
    unsigned x = size < width ? (width - size) / 2 : 0;
    for (; *s; s++, x += 8 * scale) {
        const unsigned char *glyph = charge_font + (unsigned char)*s * 16;
        for (unsigned j = 0; j < 16; j++)
            for (unsigned i = 0; i < 8; i++)
                if (glyph[j] & (0x80 >> i))
                    rect(x+i*scale,y+j*scale,scale,scale,r,g,b);
    }
}

static void draw(const char *capacity_text, const char *trend,
                 const char *can_boot, const char *usb, const char *detail)
{
    rect(0,0,width,height,0,0,0);
    unsigned scale=width/(8*44);
    if (scale > height/(16*18)) scale=height/(16*18);
    if (scale < 1) scale=1;
    unsigned line=20*scale, y=height/12;
    text(y,"BATTERY",scale,160,160,160); y+=line*2;
    char percent[16];
    char *end; long capacity=strtol(capacity_text,&end,10);
    int known=*capacity_text && !*end && capacity>=0 && capacity<=100;
    if (known) snprintf(percent,sizeof(percent),"%ld%%",capacity);
    else strcpy(percent,"--");
    text(y,percent,scale*2,235,235,235); y+=line*3;
    const char *status="MEASURING CHARGE";
    if (!strcmp(trend,"gaining")) status="BATTERY IS CHARGING";
    else if (!strcmp(trend,"not-gaining")) status="USE A WALL CHARGER";
    else if (!strcmp(trend,"full")) status="BATTERY FULL";
    else if (!strcmp(trend,"unknown")) status="CHARGE DATA UNAVAILABLE";
    char status_line[96];
    if (detail && *detail && strcmp(detail, "-") != 0) {
        char clean[48];
        size_t n = strlen(detail);
        if (n >= sizeof(clean)) n = sizeof(clean) - 1;
        for (size_t i = 0; i < n; i++) clean[i] = (detail[i] == '_') ? ' ' : detail[i];
        clean[n] = '\0';
        snprintf(status_line, sizeof(status_line), "%s (%s)", status, clean);
    } else {
        snprintf(status_line, sizeof(status_line), "%s", status);
    }
    text(y,status_line,scale,100,210,140); y+=line*2;
    text(y,!strcmp(can_boot,"yes") ? "PRESS POWER TO START" :
         "START BLOCKED: STORAGE NOT READ-ONLY",scale,210,210,210); y+=line*2;
    text(y,"HOLD POWER 2s FOR FASTBOOT",scale,180,180,180); y+=line*2;
    text(y,"TAP KEY TO WAKE WHEN BLANK",scale,145,145,145); y+=line*2;
    text(y,!strcmp(usb,"ready") ? "USB STATUS AVAILABLE" :
         "USB STATUS NOT CONNECTED",scale,120,120,120);
}

static void refresh_from_file(const char *path)
{
    char capacity[16]="NA", trend[32]="measuring", boot[8]="no", usb[32]="unavailable", detail[48]="-";
    FILE *state = fopen(path, "r");
    if (state) {
        int n = fscanf(state, "%15s %31s %7s %31s %47s", capacity, trend, boot, usb, detail);
        fclose(state);
        if (n >= 4)
            draw(capacity, trend, boot, usb, n >= 5 ? detail : "-");
    }
}

static int open_panel(void)
{
    for (unsigned n=0; n<16; n++) {
        char path[64]; snprintf(path,sizeof(path),"/dev/dri/card%u",n);
        int fd=open(path,O_RDWR|O_CLOEXEC);
        if (fd < 0) continue;
        drmVersionPtr version=drmGetVersion(fd);
        int is_msm=version && version->name && !strcmp(version->name,"msm");
        drmFreeVersion(version);
        if (!is_msm || drmSetMaster(fd)) { close(fd); continue; }
        drmModeRes *res=drmModeGetResources(fd);
        if (!res) { close(fd); continue; }
        for (int i=0; i<res->count_connectors; i++) {
            drmModeConnector *c=drmModeGetConnector(fd,res->connectors[i]);
            if (!c) continue;
            if (c->connection != DRM_MODE_CONNECTED || !c->count_modes ||
                c->connector_type != DRM_MODE_CONNECTOR_DSI) { drmModeFreeConnector(c); continue; }
            uint32_t crtc=0;
            for (int j=0; j<c->count_encoders && !crtc; j++) {
                drmModeEncoder *e=drmModeGetEncoder(fd,c->encoders[j]);
                if (!e) continue;
                for (int k=0; k<res->count_crtcs && k<32; k++)
                    if (e->possible_crtcs & (1u<<k)) { crtc=res->crtcs[k]; break; }
                drmModeFreeEncoder(e);
            }
            drmModeModeInfo mode=c->modes[0];
            for (int j=0; j<c->count_modes; j++)
                if (c->modes[j].type & DRM_MODE_TYPE_PREFERRED) { mode=c->modes[j]; break; }
            width=mode.hdisplay; height=mode.vdisplay;
            if (!crtc || width<320 || height<320 || width>4096 || height>4096) {
                drmModeFreeConnector(c); continue;
            }
            struct drm_mode_create_dumb create={.width=width,.height=height,.bpp=32};
            if (drmIoctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&create)) { drmModeFreeConnector(c); continue; }
            uint32_t fb=0;
            if (drmModeAddFB(fd,width,height,24,32,create.pitch,create.handle,&fb)) {
                drmModeFreeConnector(c); close(fd); drmModeFreeResources(res); return -1;
            }
            struct drm_mode_map_dumb map={.handle=create.handle};
            if (drmIoctl(fd,DRM_IOCTL_MODE_MAP_DUMB,&map)) {
                drmModeFreeConnector(c); close(fd); drmModeFreeResources(res); return -1;
            }
            stride=create.pitch;
            pixels=mmap(NULL,create.size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,map.offset);
            if (pixels==MAP_FAILED) { drmModeFreeConnector(c); close(fd); drmModeFreeResources(res); return -1; }
            draw("NA","measuring","no","unavailable","-");
            active_crtc = crtc;
            active_fb = fb;
            active_conn = c->connector_id;
            active_mode = mode;
            int rc=drmModeSetCrtc(fd,active_crtc,active_fb,0,0,&active_conn,1,&active_mode);
            drmModeFreeConnector(c); drmModeFreeResources(res);
            if (rc) { munmap(pixels,create.size); close(fd); return -1; }
            panel_blanked = false;
            return fd;
        }
        drmModeFreeResources(res); close(fd);
    }
    return -1;
}

static void do_blank(int display)
{
    if (panel_blanked) return;
    backlight_off();
    usleep(30000);
    if (drmModeSetCrtc(display, active_crtc, 0, 0, 0, NULL, 0, NULL) != 0)
        perror("charger-screen: CRTC blank");
    panel_blanked = true;
}

static void do_wake(int display, const char *path)
{
    refresh_from_file(path);
    if (panel_blanked) {
        if (drmModeSetCrtc(display, active_crtc, active_fb, 0, 0, &active_conn, 1, &active_mode) != 0)
            perror("charger-screen: CRTC wake");
        panel_blanked = false;
        usleep(40000);
    }
    backlight_on();
}

int main(int argc, char **argv)
{
    if ((argc==7 || argc==8) && !strcmp(argv[1],"--ppm")) {
        width=1280; height=800; stride=width*4;
        pixels=calloc(height,stride); if (!pixels) return 1;
        draw(argv[3],argv[4],argv[5],argv[6], argc==8 ? argv[7] : "-");
        FILE *out=fopen(argv[2],"wb"); if (!out) return 1;
        fprintf(out,"P6\n%u %u\n255\n",width,height);
        for (unsigned y=0; y<height; y++) for (unsigned x=0; x<width; x++) {
            uint32_t v=*(uint32_t *)(pixels+y*stride+x*4);
            unsigned char rgb[]={v>>16,v>>8,v}; fwrite(rgb,1,3,out);
        }
        fclose(out); free(pixels); return 0;
    }
    if (argc!=2) { fprintf(stderr,"usage: %s STATUS_DIRECTORY\n",argv[0]); return 64; }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigusr1; sigaction(SIGUSR1, &sa, NULL);
    sa.sa_handler = on_sigusr2; sigaction(SIGUSR2, &sa, NULL);
    sa.sa_handler = on_sigterm; sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    int events=inotify_init1(IN_CLOEXEC);
    if (events<0 || inotify_add_watch(events,argv[1],IN_MOVED_TO|IN_CLOSE_WRITE)<0) return 1;
    int display=open_panel();
    if (display<0) { perror("charging DSI scanout"); return 1; }
    char path[4096];
    if (snprintf(path,sizeof(path),"%s/screen.txt",argv[1]) >= (int)sizeof(path)) return 1;
    refresh_from_file(path);
    backlight_on();

    for (;;) {
        if (sig_quit) {
            do_blank(display);
            close(display);
            return 0;
        }
        if (sig_blank) {
            sig_blank = 0;
            do_blank(display);
        }
        if (sig_wake) {
            sig_wake = 0;
            do_wake(display, path);
        }
        struct pollfd p={.fd=events,.events=POLLIN};
        int rc = poll(&p,1,-1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        char buffer[4096];
        if (p.revents & POLLIN) {
            ssize_t count=read(events,buffer,sizeof(buffer));
            if (count<0 && errno!=EINTR) return 1;
            if (!panel_blanked)
                refresh_from_file(path);
        }
    }
}
