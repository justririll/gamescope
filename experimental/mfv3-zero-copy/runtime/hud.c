#define _GNU_SOURCE
#include <wayland-client.h>
#include "layer.h"
#include <cairo.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *shell;
static void global(void*d,struct wl_registry*r,uint32_t n,const char*i,uint32_t v){
#define GET(x,t) if(!strcmp(i,#t))x=wl_registry_bind(r,n,&t##_interface,1)
 GET(comp,wl_compositor);GET(shm,wl_shm);GET(shell,zwlr_layer_shell_v1);
}
static void gone(void*d,struct wl_registry*r,uint32_t n){}
static int configured;
static void config(void*d,struct zwlr_layer_surface_v1*l,uint32_t serial,uint32_t w,uint32_t h){
 zwlr_layer_surface_v1_ack_configure(l,serial);configured=1;
}
static void closed(void*d,struct zwlr_layer_surface_v1*l){exit(0);}
static void release(void*d,struct wl_buffer*b){*(int*)d=0;}
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static double busy(void){
 FILE*f=fopen("/sys/class/misc/open-cdsp/stats","r");double n=-1;
 if(f){if(fscanf(f,"busy_ns=%lf",&n)!=1)n=-1;fclose(f);}return n;
}
enum {W=286,H=139,S=W*H*4};
int main(int argc,char**argv){
 if(argc!=2)return 1;
 int pid=atoi(argv[1]);
 FILE*f=fopen("game.log","r+");if(!f)return 1;int enabled=1;char init[256];while(fgets(init,sizeof init,f))sscanf(init,"zc enabled=%d",&enabled);
 struct wl_display*d=wl_display_connect(NULL);if(!d)return 1;
 struct wl_registry*r=wl_display_get_registry(d);
 struct wl_registry_listener rl={global,gone};
 wl_registry_add_listener(r,&rl,NULL);wl_display_roundtrip(d);
 if(!comp||!shell||!shm)return 2;
 struct wl_surface*s=wl_compositor_create_surface(comp);
 struct wl_region*empty=wl_compositor_create_region(comp);
 wl_surface_set_input_region(s,empty);wl_region_destroy(empty);
 struct zwlr_layer_surface_v1*l=zwlr_layer_shell_v1_get_layer_surface(shell,s,NULL,3,"npufg-stats");
 struct zwlr_layer_surface_v1_listener ll={config,closed};
 zwlr_layer_surface_v1_add_listener(l,&ll,NULL);
 zwlr_layer_surface_v1_set_size(l,W,H);zwlr_layer_surface_v1_set_anchor(l,5);
 zwlr_layer_surface_v1_set_margin(l,12,0,0,12);zwlr_layer_surface_v1_set_exclusive_zone(l,-1);
 wl_surface_commit(s);while(!configured)if(wl_display_dispatch(d)<0)return 3;
 int fd=memfd_create("hud",MFD_CLOEXEC);if(ftruncate(fd,S*2))return 4;
 unsigned char*p=mmap(NULL,S*2,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);if(p==MAP_FAILED)return 5;
 struct wl_shm_pool*pool=wl_shm_create_pool(shm,fd,S*2);
 struct wl_buffer*b[2];int used[2]={0};
 struct wl_buffer_listener bl={release};
 for(int i=0;i<2;i++){b[i]=wl_shm_pool_create_buffer(pool,i*S,W,H,W*4,WL_SHM_FORMAT_ARGB8888);wl_buffer_add_listener(b[i],&bl,&used[i]);}
 double t=now(),u=busy(),history[85]={0},last=0;
 while(kill(pid,0)==0){
  usleep(1000000);if(wl_display_roundtrip(d)<0)return 6;
  int i=used[0]?1:0;if(used[i])continue;
  double a=now(),dt=a-t,v=busy();t=a;
  int changed=0,in=0,out=0,fg=0,drop=0,k;unsigned long ns;char line[256];clearerr(f);
  while(fgets(line,sizeof line,f)){
   if(sscanf(line,"zc enabled=%d",&enabled)==1){
    changed=1;in=out=fg=drop=0;last=0;memset(history,0,sizeof history);continue;
   }
   if(!strncmp(line,"zc input=",9))in++;
   if(sscanf(line,"zc feedback=%d ns=%lu",&k,&ns)==2){
    if(!ns){drop++;continue;}
    if(ns<=last)continue;
    if(last){memmove(history,history+1,84*sizeof(double));history[84]=(ns-last)/1e6;}
    last=ns;out++;fg+=k==2;
   }
  }
  if(ftell(f)>16*1024*1024 && ftruncate(fileno(f),0)==0)rewind(f);
  if(!out&&!in&&!changed)continue;
  cairo_surface_t*cs=cairo_image_surface_create_for_data(p+i*S,CAIRO_FORMAT_ARGB32,W,H,W*4);
  cairo_t*c=cairo_create(cs);cairo_set_operator(c,CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(c,.025,.04,.075,.88);cairo_paint(c);
  cairo_select_font_face(c,"monospace",CAIRO_FONT_SLANT_NORMAL,CAIRO_FONT_WEIGHT_BOLD);
  char text[100];
#define ROW(y,size,r,g,blue,...) do{snprintf(text,sizeof text,__VA_ARGS__);cairo_set_font_size(c,size);cairo_set_source_rgb(c,r,g,blue);cairo_move_to(c,12,y);cairo_show_text(c,text);}while(0)
  if(enabled){ROW(22,15,.3,1,.75,"[F8] FG x2    MFNet v3  1080p");}
  else {ROW(22,15,1,.75,.3,"[F8] FG OFF   Original  1080p");}
  ROW(48,20,1,1,1,"GAME %3.0f   OUT %3.0f FPS",in/dt,out/dt);
  ROW(69,14,.5,.82,1,"FG %3.0f/s   DROP %3.0f/s",fg/dt,drop/dt);
  ROW(89,14,1,.82,.39,"NPU %3.0f%%    FRAME %5.1f ms",v<0?0:(v-u)/dt/1e7,out?dt*1000/out:0);u=v;
  cairo_set_source_rgb(c,.28,.96,.72);cairo_set_line_width(c,1.5);
  for(int j=0;j<85;j++)cairo_line_to(c,13+j*3.1,131-(history[j]>65?65:history[j])*.5);
  cairo_stroke(c);cairo_destroy(c);cairo_surface_destroy(cs);
  used[i]=1;wl_surface_attach(s,b[i],0,0);wl_surface_damage(s,0,0,W,H);wl_surface_commit(s);wl_display_flush(d);
  fprintf(stderr,"enabled=%d in=%d out=%d fg=%d drop=%d busy=%.0f\n",enabled,in,out,fg,drop,v);
 }
}
