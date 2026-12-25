/* Persistent ALttP worlds. Reference: snesrev/zelda3 fbbb3f9 (MIT),
 * overworld.c, sprite.c and variables.h. Guest routines execute through the
 * normal AOT/LLE bridge; loaders never run on the real player's machine.
 * Current milestone and limitations are recorded in docs/SEAMLESS-WORLD.md.
 */
#include "zelda_world.h"
#ifdef RECOMP_LAUNCHER
#include "recomp_launcher.h"
#ifdef RECOMP_LAUNCHER_HAS_CAMERA_ZOOM
#include "recomp_camera.h"
#endif
#endif
#include "zelda_world_coordinates.h"
#include "zelda_world_terrain.h"
#include "zelda_dungeon_graph.h"
#include "zelda_indoor_view.h"
#include "zelda_rtl.h"
#include "common_rtl.h"
#include "common_cpu_infra.h"
#include "cpu_state.h"
#include "snes/interp_bridge.h"
#include "snes/ppu.h"
#include "snes/saveload.h"
#include "debug_server.h"
#include "config.h"
#include "desktop/opengl.h"
#include "desktop/display_aspect.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ZW_OUTDOOR_AREAS=128, ZW_AREAS=128+ZD_ROOM_COUNT, ZW_MAP=4096, ZW_WORLD=4096, ZW_HUD=64, ZW_EXTRA_POOLS=8 };
typedef struct WorldPiece {int16_t x,y;uint16_t tile;uint8_t flags,size;} WorldPiece;
/* Eight authored actors leave native slots for probes, enemy missiles and
 * other dynamic children. Each additional pool keeps an independent native
 * context; terrain, graphics and persistent player progress remain shared. */
typedef struct WorldActorPool {
 uint8_t ram[0x20000];
 uint16_t interactive[16];
 WorldPiece pieces[1024];
 uint64_t ticks;
 unsigned piece_count;
 struct WorldActorPool *next;
} WorldActorPool;
typedef struct WorldBackground {
 uint16_t scroll[4],fixed;
 uint8_t main,sub,math,select;
} WorldBackground;
/* ROM's canonical area-head table, not a rectangular room-ID assumption.
 * Each cell is 512px. Four cells may share one 1024px native area. */
#define heads (RomPtr(0x02a5ec))
typedef struct WorldArea {
  uint8_t ram[0x20000];
  uint16_t interactive[16];
  uint16_t vram[0x8000], palette[256];
  uint16_t tiles[ZW_MAP];
  uint32_t *raster;
  uint8_t *raster_priority;
  uint64_t ticks;
  uint64_t raster_lamp;
  unsigned size;
  WorldPiece pieces[1024];
  unsigned piece_count;
  uint8_t obsel;
  WorldBackground background;
  bool valid, dirty, populated, raster_flash;
  bool stale;             /* some terrain tiles below changed since the raster */
  uint8_t stale_tiles[1024];
  WorldActorPool *pools;
} WorldArea;
static WorldArea *areas[ZW_AREAS];
static ZeldaDungeonTopology dungeon_topology[ZD_ROOM_COUNT];
static bool dungeon_topology_ready;
static bool enabled, atlas;
enum { ZW_ZOOM_NORMAL=3 }; /* 100%: window pixels per game pixel */
static int zoom=ZW_ZOOM_NORMAL, active_world=-1, camera_x, camera_y;
static uint32_t *canvas;
static uint8_t *canvas_priority;
static size_t canvas_capacity;
static int picture_width, picture_height;
static uint64_t decoded, failures;
static double decode_ms, render_ms;
static double simulation_ms;
static int drawable_w=1536,drawable_h=864;
static bool collision_window;
static int collision_x,collision_y,collision_world,last_area=-1;
static unsigned collision_extent=64;
static uint16_t collision_before[ZW_MAP];
static ZeldaWorldTerrainEdits terrain_edits;
static ZeldaWorldTerrainEdits *active_terrain_edits;
static uint64_t handoffs;
static int native_oam_x,native_oam_y;
static unsigned last_call;
static WorldArea *sim_area;
static WorldActorPool *sim_pool;
static uint16_t sim_interactive[16];
static bool sim_event_requested;
static int live_simulated_area=-1;
static bool interaction_context_changed;
static bool sim_reward;
static bool live_projection,live_first_actor,live_pieces_valid;
static unsigned live_area,live_piece_count;
static WorldPiece live_pieces[1024];
static uint16_t live_scroll[4];
static uint8_t live_native_oam[0x2a0];
static bool link_projection,link_projected;
static uint16_t link_scroll[4];
static uint8_t link_native_oam[0x2a0],link_allocator[12],link_pointer[4];
static WorldPiece weapon_pieces[1024];
static unsigned weapon_piece_count;
static bool weapon_projection;
static int weapon_scroll_x,weapon_scroll_y;
static uint16_t weapon_adjusted_scroll[4];
static uint16_t weapon_player_area,weapon_area_bound,weapon_source_area;
static int projected_weapon=-1;
static bool projected_arrow;
static uint8_t weapon_oam_allocator[12],weapon_oam_pointer[4];
static uint16_t bomb_damage_mask;
static uint8_t bomb_damage_image[10][0x1000];
static uint8_t medallion_image[0x20000];
static bool medallion_pending;
static unsigned medallion_slot;
typedef struct NativeSecretContext {bool active;uint16_t area,pos,stack;} NativeSecretContext;
static NativeSecretContext secret_context;
typedef struct NativePuzzleContext {
 bool active,peg;uint16_t stack,area,pos;int x,y,world;unsigned extent;
} NativePuzzleContext;
static NativePuzzleContext puzzle_context;
static bool dungeon_collision_rooms[ZD_ROOM_COUNT];
typedef struct NativeDungeonSample {bool active;uint16_t stack,index;uint8_t original;} NativeDungeonSample;
static NativeDungeonSample dungeon_sample;
typedef struct ArrowTarget {uint16_t area;uint8_t pool,slot,type,valid;uint16_t spawn;} ArrowTarget;
typedef struct NativeWeapon {uint8_t fields[38];} NativeWeapon;
static ArrowTarget arrow_targets[5];
static uint16_t arrow_collision_mask,arrow_resolved_mask;
static uint8_t arrow_collision_image[5][0x1000];
/* Repeat one original weapon transaction against a different native actor
 * pool. Its pre-entry image includes the exact collision terrain window.
 * Only its impact result is published; movement/timers run once live. */
static uint8_t other_weapon_image[10][0x20000];
static uint16_t other_weapon_mask,other_weapon_resolved;
static bool replaying_weapon,replayed_weapon_hit;
static bool spawn_view;
static uint16_t spawn_scroll_x,spawn_scroll_y;
static int sim_scroll_x,sim_scroll_y;
static uint64_t actor_hooks;
static bool held_transition_velocity;
static uint8_t held_vx,held_vy;
extern void (*g_interp_bridge_pc_hook)(uint32_t,int,int);
static void (*previous_pc_hook)(uint32_t,int,int);
static SDL_mutex *command_mutex;
static SDL_Window *world_window;
static uint64_t ui_resume_deadline;
static bool ui_paused;
static int ui_pause_request=-1;
static uint32_t hud_pixels[256*240];
enum { WORLD_UI_NONE, WORLD_UI_HUD, WORLD_UI_INVENTORY, WORLD_UI_DIALOGUE };
static unsigned hud_kind;
static bool command_pending,command_ready;
static char pending_command[64],pending_args[512],command_reply[4096];
static void service_commands(void);
static void replay_boundary(uint32_t *inputs);
static void commit_collision(void);
static bool use_area_collision(unsigned id);
static bool use_world_collision(int x,int y,int world);
static bool prepare_actor_collision(const uint8_t *ram,int world);
static bool run_terrain_scope(bool (*callback)(void *),void *context,unsigned budget,int world);
static void select_interaction_context(void);
static void restore_geographic_context(void);
static bool adopt_area(unsigned id,bool crossing);
static bool world_projectile(unsigned type);
static int quake_background_y(void) {
 for(unsigned k=0;k<10;k++)if(g_ram[0xc4a+k]==28)return (int16_t)(uint16_t)(g_ram[0x11c]|g_ram[0x11d]<<8);
 return 0;
}
static bool other_projectile(unsigned type) {return type==1||type==2||type==5||type==11||type==12||type==31||type==44;}
static uint64_t digest_bytes(const uint8_t*p,size_t n);
typedef struct ReplayDigest {uint64_t all,core,world;size_t bytes;} ReplayDigest;
static struct {
 int phase,n,index,first_bad;
 uint32_t inputs;
 bool final_equal;
 size_t cap,checkpoint_bytes,final_bytes,first_diff;
 uint8_t *checkpoint,*scratch,*final;
 ReplayDigest digests[600],expected,actual;
} replay;
static uint16_t rd16(unsigned off) {return g_ram[off]|g_ram[off+1]<<8;}
static void wr16(unsigned off,unsigned n) {g_ram[off]=(uint8_t)n;g_ram[off+1]=(uint8_t)(n>>8);}
/* The vertical pair follows BG3 X at $E4; these are not four
 * consecutive words. Projection must restore BG2 Y as well as BG1 Y. */
static const uint8_t scroll_offsets[4]={0xe0,0xe2,0xe6,0xe8};
static int clamp(int x,int a,int b) {return x<a?a:x>b?b:x;}
static uint16_t whiten_background(uint16_t c) {
 unsigned r=clamp((c&31)+14,0,31),g=clamp(((c>>5)&31)+14,0,31),b=clamp(((c>>10)&31)+14,0,31);
 return (uint16_t)(r|(g<<5)|(b<<10));
}
static bool native_background_flash(void) {
 /* Recognize the original $0E:D757 palette transform in the actual PPU,
  * so replay/save-load and frozen redraw derive it from native state. */
 bool changed=false;
 for(unsigned i=32;i<128;i++) {
  uint16_t base=rd16(0xc300+i*2),now=g_ppu->cgram[i];
  if(now!=whiten_background(base))return false;
  changed|=now!=base;
 }
 return changed;
}
static uint16_t background_palette(const WorldArea*r,unsigned index) {
 if(!r->raster_flash)return r->palette[index];
 if(!index)return r->palette[0]?whiten_background(r->palette[32]):0;
 return index>=32&&index<128?whiten_background(r->palette[index]):r->palette[index];
}
static uint64_t lamp_projection(const WorldArea*r,int*dx,int*dy,int*qx,int*qy) {
 if(!r->ram[0x1b]||!r->ram[0x458]||!r->ram[0xc005]||r->ram[0x45a])return 0;
 *dx=(int16_t)(uint16_t)(rd16(0xe0)-rd16(0xe2));*dy=(int16_t)(uint16_t)(rd16(0xe6)-rd16(0xe8));
 *qx=((rd16(0x22)+8+*dx)&511)>>8;*qy=((rd16(0x20)+12+*dy)&511)>>8;
 bool live=g_ram[0x458]&&g_ram[0xc005]&&!g_ram[0x45a];
 return (uint16_t)*dx|((uint64_t)(uint16_t)*dy<<16)|((uint64_t)*qx<<32)|((uint64_t)*qy<<33)|
  (UINT64_C(1)<<34)|((uint64_t)live<<35);
}
static unsigned owner(unsigned id) {return id>=ZW_OUTDOOR_AREAS?id:heads[id&63]|(id&64);}
static int area_x(unsigned id) {return id>=ZW_OUTDOOR_AREAS?((id-ZW_OUTDOOR_AREAS)&15)*512:(id&7)*512;}
static int area_y(unsigned id) {return id>=ZW_OUTDOOR_AREAS?((id-ZW_OUTDOOR_AREAS)>>4)*512:((id&63)>>3)*512;}
static int area_world(unsigned id) {return id>=ZW_OUTDOOR_AREAS?ZW_OUTDOOR_AREAS:id&64;}
static unsigned native_area(void) {return g_ram[0x1b]?ZW_OUTDOOR_AREAS+rd16(0x48e):owner(rd16(0x8a));}
static bool dungeon_inventory(void) {return enabled&&g_ram[0x1b]&&g_ram[0x10]==14&&g_ram[0x10c]==7&&g_ram[0x11]==1;}
static bool dungeon_playable(void) {return enabled&&g_ram[0x1b]&&g_ram[0x10]==7&&g_ram[0x11]==0&&rd16(0xa0)<ZD_ROOM_COUNT;}
static bool projected_dungeon(void) {return dungeon_inventory()||(enabled&&g_ram[0x1b]&&((g_ram[0x10]==7)||(g_ram[0x10]==14&&g_ram[0x10c]==7&&g_ram[0x11]==2))&&rd16(0xa0)<ZD_ROOM_COUNT);}
static bool projected_scene(void);
static unsigned area_size(unsigned id) {
 if(id>=ZW_OUTDOOR_AREAS)return 512;
 for(unsigned i=0;i<64;i++)if(i!=(id&63)&&heads[i]==(id&63))return 1024;
 return 512;
}
static bool playable(void) {return enabled&&g_ram[0x10]==9&&g_ram[0x11]==0&&rd16(0x8a)<128;}
static bool overworld_inventory(void) {
 return enabled&&g_ram[0x10]==14&&g_ram[0x10c]==9&&g_ram[0x11]==1&&rd16(0x8a)<128;
}
static bool native_dialogue(void) {
 return enabled&&g_ram[0x10]==14&&g_ram[0x11]==2&&
  ((!g_ram[0x1b]&&g_ram[0x10c]==9)||(g_ram[0x1b]&&g_ram[0x10c]==7));
}
static bool native_world_map(void) {
 return enabled&&g_ram[0x10]==14&&g_ram[0x10c]==9&&g_ram[0x11]==7;
}
static bool native_map_fade(void) {
 return native_world_map()&&g_ram[0x200]==0&&(g_ram[0x94]&7)==1;
}
static bool native_map_transition(void) {
 return native_map_fade()||(enabled&&g_ram[0x10]==9&&g_ram[0x11]>=32&&g_ram[0x11]<=34);
}
static bool outdoor_iris(void) {
 return enabled&&!g_ram[0x1b]&&(g_ram[0x10]==15||g_ram[0x10]==16)&&rd16(0x8a)<128;
}
static bool outdoor_walk(void) {
 return enabled&&g_ram[0x10]==9&&g_ram[0x11]>=9&&g_ram[0x11]<=11&&rd16(0x8a)<128;
}
static bool projected_outdoors(void) {
 return playable()||overworld_inventory()||native_dialogue()||native_map_fade()||outdoor_iris()||outdoor_walk();
}
static bool projected_scene(void) {return projected_outdoors()||projected_dungeon();}
static bool call(unsigned pc,unsigned p,unsigned a,unsigned x,unsigned y) {
  /* A synthetic native return frame is private to this scope. The bridge
   * stops when RTS/RTL returns past its entry, before executing the sentinel.
   * Widths are the original entry ABI, never inherited from another loader. */
  last_call=pc;
  unsigned frame=pc==0x01b8bf||pc==0x00e19b||pc==0x00d394||pc==0x00d337||pc==0x02c630||pc==0x09c114||pc==0x0ed5a8||pc==0x09c499||pc==0x09c22f||pc==0x068328||pc==0x06ec5c||pc==0x0680fa||pc==0x0bfe70?3:2;
  g_cpu.S=(uint16_t)(0x1ff-frame);g_cpu.D=0;/* The dungeon drawer is bank-1 code reading bank-0 object/door tables
   * ($00:99C6, $00:9B52). Its original caller supplies DB=0. */
  g_cpu.DB=(uint8_t)((pc==0x02c57b||pc==0x01b8bf||pc==0x028aef||pc==0x09c114)?0:pc>>16);g_cpu.PB=(uint8_t)(pc>>16);
  g_cpu.P=(uint8_t)(p|4);g_cpu.emulation=0;cpu_p_to_mirrors(&g_cpu);
  g_cpu.A=(uint16_t)a;g_cpu.X=(uint16_t)x;g_cpu.Y=(uint16_t)y;
  g_cpu.host_return_valid=0;
  g_ram[g_cpu.S+1]=0xfe;g_ram[g_cpu.S+2]=0xff;
  if(frame==3)g_ram[g_cpu.S+3]=(uint8_t)(pc>>16);
  if(cpu_dispatch_has_entry(&g_cpu,pc))
    return cpu_dispatch_pc_paired(&g_cpu,pc,(uint8_t)frame)==RECOMP_RETURN_NORMAL;
  return interp_bridge_run(&g_cpu,pc)!=0;
}
static uint32_t color(unsigned p) {
 unsigned r=p&31,g=(p>>5)&31,b=(p>>10)&31;
 return 0xff000000u|((r<<3|r>>2)<<16)|((g<<3|g>>2)<<8)|(b<<3|b>>2);
}
static void capture_background(WorldArea*r) {
 WorldBackground previous=r->background;
 for(unsigned i=0;i<4;i++)r->background.scroll[i]=rd16(scroll_offsets[i]);
 r->background.main=g_ram[0x1c];r->background.sub=g_ram[0x1d];
 r->background.select=g_ram[0x99];r->background.math=g_ram[0x9a];
 r->background.fixed=(g_ram[0x9c]&31)|((g_ram[0x9d]&31)<<5)|((g_ram[0x9e]&31)<<10);
 if(r->ram[0x1b]&&(previous.main!=r->background.main||previous.sub!=r->background.sub||
    previous.math!=r->background.math||previous.select!=r->background.select||previous.fixed!=r->background.fixed||
    ((previous.scroll[0]-previous.scroll[1])&511)!=((r->background.scroll[0]-r->background.scroll[1])&511)||
    ((previous.scroll[2]-previous.scroll[3])&511)!=((r->background.scroll[2]-r->background.scroll[3])&511)))r->dirty=true;
}
static unsigned tile_color(const WorldArea*r,unsigned tile,unsigned x,unsigned y) {
 if(tile&0x4000)x=7-x;if(tile&0x8000)y=7-y;
 unsigned adr=(0x2000+(tile&1023)*16+y)&0x7fff;
 unsigned a=r->vram[adr],b=r->vram[(adr+8)&0x7fff],s=7-x;
 unsigned p=((a>>s)&1)|(((a>>(8+s))&1)<<1)|(((b>>s)&1)<<2)|(((b>>(8+s))&1)<<3);
 return p?((tile>>10)&7)*16+p:0;
}
/* Dungeon Map8 buffers contain all four quadrants in row order. Their
 * two backgrounds share a character base but keep native priority/scroll. */
static unsigned dungeon_layer(const WorldArea*r,unsigned layer,int wx,int wy,unsigned*rank) {
 unsigned x=(unsigned)(wx+(layer?0:(int)r->background.scroll[0]-r->background.scroll[1]))&511;
 unsigned y=(unsigned)(wy+(layer?0:(int)r->background.scroll[2]-r->background.scroll[3]))&511;
 unsigned off=((y>>3)*64+(x>>3))*2;
 unsigned tile=layer?r->tiles[off/2]:(r->ram[0x4000+off]|r->ram[0x4001+off]<<8);
 unsigned p=tile_color(r,tile,x&7,y&7);
 *rank=p?(layer?(tile&0x2000?8:5):(tile&0x2000?9:6)):0;
 return p;
}
static const WorldArea *background_math_area(const WorldArea*r) {
 /* Prologue rain and lightning are one live overlay. Independently decoded
  * neighbors do not advance its weather handler; use the active storm's
  * texture, scroll and blend state across the connected outdoor view. */
 if(active_world==0 && g_ram[0xf3c5]<2 && !r->ram[0x1b]) {
  unsigned id=native_area();
  const WorldArea*live=id<ZW_AREAS?areas[id]:NULL;
  if(live && live->valid && !live->ram[0x1b])return live;
 }
 return r;
}
static uint32_t background_math(const WorldArea*r,uint32_t rgb,unsigned layer,int wx,int wy) {
 if(layer==4)wy+=quake_background_y();
 const WorldArea*math_area=background_math_area(r);
 const WorldBackground*b=&math_area->background;
 if(!(b->math&(1u<<layer)))return rgb;
 unsigned other=b->fixed;bool half=(b->math&0x40)!=0;
 if(b->select&2) {
  unsigned p=0;
  if(r->ram[0x1b]) {
   unsigned best=0;
   for(unsigned layer=0;layer<2;layer++)if(b->sub&(1u<<layer)) {
    unsigned rank=0,pixel;int dx,dy,qx,qy;
    uint64_t lamp=layer==0?lamp_projection(r,&dx,&dy,&qx,&qy):0;
    if(lamp) {
     /* BG1 stores four256px lamp orientations. Native scanout sees one;
      * a whole-room/world canvas must not wrap into the other three or
      * create another lamp in every cached room. Use the live mask once. */
     if(!(lamp&(UINT64_C(1)<<35))||wx+dx<qx*256||wx+dx>=qx*256+256||
        wy+dy<qy*256||wy+dy>=qy*256+256)continue;
     WorldArea*live=native_area()<ZW_AREAS?areas[native_area()]:NULL;
     if(!live)continue;
     pixel=dungeon_layer(live,layer,wx,wy,&rank);
    }else pixel=dungeon_layer(r,layer,wx,wy,&rank);
    if(rank>best){best=rank;p=pixel;}
   }
  }else if(b->sub&1) {
   unsigned x=(wx+b->scroll[0]-b->scroll[1])&511,y=(wy+b->scroll[2]-b->scroll[3])&511;
   unsigned tx=x>>3,ty=y>>3;
   unsigned tile=math_area->vram[0x1000+(tx>>5)*0x400+(ty>>5)*0x800+(ty&31)*32+(tx&31)];
   p=tile_color(math_area,tile,x&7,y&7);
  }
  if(p)other=background_palette(math_area,p);else half=false;
 }
 unsigned result=0;
 for(unsigned c=0;c<3;c++) {
  int a=(rgb>>(16-c*8+3))&31,v=(other>>(c*5))&31;
  int sum=(b->math&0x80)?a-v:a+v;
  if(half)sum=sum<0?0:sum>>1;
  result|=(unsigned)clamp(sum,0,31)<<(c*5);
 }
 return color(result);
}
/* The outdoor overlay (rain, clouds, fog) as 512x512 colors, one 5-bit channel
 * per byte. The top bit marks pixels whose sum is halved. Scrolling only moves
 * where a row starts, so this changes with the overlay's tiles and colors. */
static const uint32_t*outdoor_overlay(const WorldArea*m) {
 static uint32_t pixels[512*512];
 static struct {uint16_t vram[0x5000],palette[256],fixed;uint8_t select,sub,half,flash;bool valid;} key;
 const WorldBackground*b=&m->background;
 const uint8_t select=b->select&2,sub=b->sub&1,half=b->math&0x40;
 if(key.valid&&key.fixed==b->fixed&&key.select==select&&key.sub==sub&&key.half==half&&key.flash==m->raster_flash&&
    !memcmp(key.palette,m->palette,sizeof key.palette)&&!memcmp(key.vram,m->vram+0x1000,sizeof key.vram))return pixels;
 key.valid=true;key.fixed=b->fixed;key.select=select;key.sub=sub;key.half=half;key.flash=m->raster_flash;
 memcpy(key.palette,m->palette,sizeof key.palette);memcpy(key.vram,m->vram+0x1000,sizeof key.vram);
 const uint32_t fixed=(uint32_t)(b->fixed&31)<<16|(uint32_t)(b->fixed>>5&31)<<8|(b->fixed>>10&31);
 for(unsigned y=0;y<512;y++)for(unsigned x=0;x<512;x++) {
  uint32_t c=fixed|(half&&!select?0x80000000u:0);
  if(select&&sub) {
   unsigned tx=x>>3,ty=y>>3,tile=m->vram[0x1000+(tx>>5)*0x400+(ty>>5)*0x800+(ty&31)*32+(tx&31)];
   unsigned p=tile_color(m,tile,x&7,y&7);
   if(p) {
    p=background_palette(m,p);
    c=(uint32_t)(p&31)<<16|(uint32_t)(p>>5&31)<<8|(p>>10&31)|(half?0x80000000u:0);
   }
  }
  pixels[y*512+x]=c;
 }
 return pixels;
}
/* background_math for a row of outdoor terrain pixels. Bit 5 of each byte
 * catches the carry or borrow; the loops are plain so that they vectorize. */
static void outdoor_math_row(const WorldArea*m,const uint32_t*overlay,uint32_t*restrict pixels,
    const uint8_t*restrict priority,int n,int wx,int wy) {
 const WorldBackground*b=&m->background;
 const uint32_t solid=b->math&2?~0u:0,backdrop=b->math&32?~0u:0;
 const uint32_t*row=overlay+(size_t)((unsigned)(wy+b->scroll[2]-b->scroll[3])&511)*512;
 for(int x=0;x<n;) {
  const unsigned u=(unsigned)(wx+x+b->scroll[0]-b->scroll[1])&511;
  const int run=n-x<(int)(512-u)?n-x:(int)(512-u);
  const uint32_t*restrict over=row+u;uint32_t*restrict to=pixels+x;const uint8_t*restrict above=priority+x;
  if(b->math&0x80)for(int i=0;i<run;i++) {
   const uint32_t half=0u-(over[i]>>31),use=above[i]?solid:backdrop;
   uint32_t sum=((to[i]>>3&0x1f1f1f)|0x202020)-(over[i]&0x1f1f1f),keep=sum>>5&0x010101;
   sum&=(keep<<5)-keep;
   sum=(sum&~half)|(sum>>1&0x0f0f0f&half);
   to[i]=(to[i]&~use)|((0xff000000u|sum<<3|(sum>>2&0x070707))&use);
  }else for(int i=0;i<run;i++) {
   const uint32_t half=0u-(over[i]>>31),use=above[i]?solid:backdrop;
   uint32_t sum=(to[i]>>3&0x1f1f1f)+(over[i]&0x1f1f1f),carry=sum>>5&0x010101;
   sum=((sum|((carry<<5)-carry))&0x1f1f1f&~half)|(sum>>1&0x1f1f1f&half);
   to[i]=(to[i]&~use)|((0xff000000u|sum<<3|(sum>>2&0x070707))&use);
  }
  x+=run;
 }
}
static uint32_t tile_pixel(const WorldArea *r,unsigned tile,unsigned x,unsigned y,uint8_t*priority) {
 if(tile&0x4000)x=7-x;if(tile&0x8000)y=7-y;
 unsigned adr=(0x2000+(tile&1023)*16+y)&0x7fff;
 unsigned a=r->vram[adr],b=r->vram[(adr+8)&0x7fff],s=7-x;
 /* Planes 0/1 share one word; planes 2/3 share the next 8-word row. */
 unsigned p=((a>>s)&1)|(((a>>(8+s))&1)<<1)|(((b>>s)&1)<<2)|(((b>>(8+s))&1)<<3);
 /* Mode 1 BG2: low priority is above OBJ 0/1, high above OBJ 0/1/2.
  * Color zero is transparent for priority even though it displays backdrop. */
 *priority=p?(tile&0x2000?3:2):0;
 return color(background_palette(r,p?((tile>>10)&7)*16+p:0));
}
static void clear_stale(WorldArea*r) {
 if(r->stale)memset(r->stale_tiles,0,sizeof r->stale_tiles);
 r->stale=false;
}
static void rasterize(unsigned id) {
 WorldArea *r=areas[id];if(!r)return;
 bool flash=native_background_flash();if(flash!=r->raster_flash){r->raster_flash=flash;r->dirty=true;}
 int dx,dy,qx,qy;uint64_t lamp=lamp_projection(r,&dx,&dy,&qx,&qy);
 if(lamp!=r->raster_lamp){r->raster_lamp=lamp;r->dirty=true;}
 if(!r->dirty&&r->stale&&id>=ZW_OUTDOOR_AREAS) {
  /* Dungeon pixels blend two layers; redraw the room if it shows a new tile. */
  for(unsigned i=0;i<4096&&!r->dirty;i++)
   r->dirty=r->stale_tiles[r->tiles[i]&1023]||
     r->stale_tiles[(r->ram[0x4000+i*2]|r->ram[0x4001+i*2]<<8)&1023];
 }
 if(!r->dirty&&(!r->stale||id>=ZW_OUTDOOR_AREAS)){clear_stale(r);return;}
 const bool all=r->dirty||!r->raster||!r->raster_priority;
 unsigned size=r->size;
 if(!r->raster)r->raster=malloc((size_t)size*size*4);
 if(!r->raster_priority)r->raster_priority=malloc((size_t)size*size);
 if(!r->raster||!r->raster_priority){failures++;return;}
 if(id>=ZW_OUTDOOR_AREAS) {
  for(unsigned y=0;y<512;y++)for(unsigned x=0;x<512;x++) {
   unsigned best=0,pixel=0,selected=5;
   for(unsigned layer=0;layer<2;layer++)if(r->background.main&(1u<<layer)) {
    unsigned rank=0,p=dungeon_layer(r,layer,(int)x,(int)y,&rank);
    if(rank>best){best=rank;pixel=p;selected=layer;}
   }
   size_t i=(size_t)y*512+x;
   r->raster_priority[i]=best?(best>=8?3:2):0;
   r->raster[i]=background_math(r,color(background_palette(r,pixel)),selected,(int)x+area_x(id),(int)y+area_y(id));
  }
  r->dirty=false;clear_stale(r);return;
 }
 for(unsigned my=0;my<size/16;my++)for(unsigned mx=0;mx<size/16;mx++) {
  unsigned mt=r->tiles[my*64+mx];
  if(mt>=3752)mt=0;
  const uint8_t *def=RomPtr(0x0f8000+mt*8);
  for(unsigned q=0;q<4;q++) {
   unsigned tile=def[q*2]|def[q*2+1]<<8;
   if(!all&&!r->stale_tiles[tile&1023])continue;
   for(unsigned y=0;y<8;y++)for(unsigned x=0;x<8;x++) {
    size_t i=(my*16+(q>>1)*8+y)*size+mx*16+(q&1)*8+x;
    r->raster[i]=tile_pixel(r,tile,x,y,&r->raster_priority[i]);
   }
  }
 }
 r->dirty=false;clear_stale(r);
}
/* Outdoor native actor fields, including the word-sized authored spawn ID.
 * Portals and held actors travel in the live CPU context; cached pools must
 * never acquire a second owner when Link crosses an ordinary seam. */
typedef struct NativeActor {uint8_t fields[60];} NativeActor;
static NativeActor mirrored_actor;
static int mirrored_slot=-1;
static const uint32_t actor_fields[]={0xb58,0xb6b,0xb89,0xba0,0xbb0,0xbe0,
 0xc9a,0xcaa,0xcba,0xcd2,0xce2,0x1f9c2,0x1fa1c,0x1fa2c,0x1fa3c,0x1fa4c};
static void read_actor(NativeActor*out,const uint8_t*ram,unsigned k) {
 unsigned n=0;
 for(unsigned i=0;i<sizeof actor_fields/sizeof *actor_fields;i++)out->fields[n++]=ram[actor_fields[i]+k];
 for(unsigned a=0xd00;a<=0xf90;a+=16)out->fields[n++]=ram[a+k];
 out->fields[n++]=ram[0xbc0+k*2];out->fields[n]=ram[0xbc1+k*2];
}
static void write_actor(uint8_t*ram,unsigned k,const NativeActor*in) {
 unsigned n=0;
 for(unsigned i=0;i<sizeof actor_fields/sizeof *actor_fields;i++)ram[actor_fields[i]+k]=in->fields[n++];
 for(unsigned a=0xd00;a<=0xf90;a+=16)ram[a+k]=in->fields[n++];
 ram[0xbc0+k*2]=in->fields[n++];ram[0xbc1+k*2]=in->fields[n];
}
static void copy_actor_context(uint8_t *to,const uint8_t *from) {
 memcpy(to+0xb00,from+0xb00,0x58); /* the eight native overlord records */
 memcpy(to+0xcca,from+0xcca,8);
 for(unsigned k=0;k<16;k++){NativeActor a;read_actor(&a,from,k);write_actor(to,k,&a);}
 /* Never copy the surrounding player/history/reward/OAM globals. In
  * particular $FC2/$FC4 are Link's previous position, used by dialogue. */
 to[0xfb3]=from[0xfb3];to[0xfb4]=from[0xfb4];to[0xfb6]=from[0xfb6];to[0xfb7]=from[0xfb7];
}
static bool traveling_actor(const uint8_t*ram,unsigned k) {
 return ram[0xdd0+k]&&(ram[0xe20+k]==0x6c||ram[0xdd0+k]==10);
}
static void remove_cached_travelers(uint8_t*ram) {
 for(unsigned k=0;k<16;k++)if(traveling_actor(ram,k))ram[0xdd0+k]=0;
}
static const uint16_t weapon_fields[]={0x380,0x385,0x38a,0x38f,0x394,0x39f,0x3a4,0x3a9,
 0x3b1,0x3c5,0x3ca,0x3cf,0x3d5,0x3db,0x3e4,0x3ea};
static void read_weapon(NativeWeapon*out,const uint8_t*ram,unsigned k) {
 unsigned n=0;
 for(unsigned a=0x280;a<=0x2a8;a+=10)out->fields[n++]=ram[a+k];
 for(unsigned a=0xbf0;a<=0xc90;a+=10)out->fields[n++]=ram[a+k];
 for(unsigned i=0;i<sizeof weapon_fields/sizeof *weapon_fields;i++)out->fields[n++]=ram[weapon_fields[i]+k];
}
static void write_weapon(uint8_t*ram,unsigned k,const NativeWeapon*in) {
 unsigned n=0;
 for(unsigned a=0x280;a<=0x2a8;a+=10)ram[a+k]=in->fields[n++];
 for(unsigned a=0xbf0;a<=0xc90;a+=10)ram[a+k]=in->fields[n++];
 for(unsigned i=0;i<sizeof weapon_fields/sizeof *weapon_fields;i++)ram[weapon_fields[i]+k]=in->fields[n++];
}
static uint8_t* target_ram(const ArrowTarget*t) {
 if(!t->valid||t->area>=ZW_AREAS||t->pool>ZW_EXTRA_POOLS||t->slot>=16||!areas[t->area])return NULL;
 if(!t->pool)return t->area==native_area()?g_ram:areas[t->area]->ram;
 WorldActorPool*p=areas[t->area]->pools;
 for(unsigned i=1;i<t->pool&&p;i++)p=p->next;
 return p?p->ram:NULL;
}
static void restore_mirrored_actor(void) {
 if(mirrored_slot>=0){write_actor(g_ram,(unsigned)mirrored_slot,&mirrored_actor);mirrored_slot=-1;}
}
/* Terrain draws from 1024 tiles at $2000. Everything else in VRAM, such as
 * Link's own animation, leaves the raster valid. */
#define ZW_TILES 0x2000
static void stale_tiles(WorldArea*r,unsigned first,unsigned count,const void*tiles) {
 const uint16_t*from=tiles;const uint16_t*to=r->vram+ZW_TILES+first*16;
 if(!memcmp(to,from,count*32))return;
 for(unsigned i=0;i<count;i++)if(memcmp(to+i*16,from+i*16,32))r->stale_tiles[first+i]=1;
 r->stale=true;
}
static void capture(unsigned id) {
 WorldArea *r=areas[id];
 if((((id>=ZW_OUTDOOR_AREAS)||!collision_window)&&memcmp(r->tiles,g_ram+0x2000,8192))||
    (id>=ZW_OUTDOOR_AREAS&&memcmp(r->ram+0x4000,g_ram+0x4000,8192))||
    memcmp(r->palette,g_ppu->cgram,sizeof r->palette/2))r->dirty=true;
 stale_tiles(r,0,1024,g_ppu->vram+ZW_TILES);
 memcpy(r->ram,g_ram,sizeof r->ram);
 if(r->populated&&id<ZW_OUTDOOR_AREAS)remove_cached_travelers(r->ram);
 if(id>=ZW_OUTDOOR_AREAS||!collision_window)memcpy(r->tiles,g_ram+0x2000,sizeof r->tiles);
 memcpy(r->ram+0x2000,r->tiles,sizeof r->tiles);
 memcpy(r->vram,g_ppu->vram,sizeof r->vram);
 memcpy(r->palette,g_ppu->cgram,sizeof r->palette);
 /* Store the area's unfiltered palette. The compositor applies a native
  * global flash to every resident area, never baking it into just one. */
 if(native_background_flash()) {
  r->palette[0]=rd16(0xc300);
  for(unsigned i=32;i<128;i++)r->palette[i]=rd16(0xc300+i*2);
 }
 r->obsel=g_ppu->obsel;
 capture_background(r);
 r->valid=true;
}
static void free_pools(WorldArea*r) {
 while(r->pools){WorldActorPool*p=r->pools;r->pools=p->next;free(p);}
}
static unsigned pool_count(const WorldArea*r) {
 unsigned n=0;for(WorldActorPool*p=r->pools;p;p=p->next)n++;return n;
}
typedef struct PoolReserve {WorldActorPool*free;} PoolReserve;
/* Budget aborts unwind C without running callback cleanup. Reserve memory
 * before entering a scope, and reclaim both unused and failed output pools
 * after it returns, as required by the guest-scope ownership contract. */
static void release_reserve(PoolReserve*r) {
 while(r->free){WorldActorPool*p=r->free;r->free=p->next;free(p);}
}
static bool prepare_reserve(PoolReserve*r) {
 r->free=NULL;
 for(unsigned i=0;i<ZW_EXTRA_POOLS;i++) {
  WorldActorPool*p=calloc(1,sizeof(*p));if(!p){release_reserve(r);return false;}
  p->next=r->free;r->free=p;
 }
 return true;
}
static bool populate_native(WorldArea*r,bool keep_live,PoolReserve*reserve) {
 if(!keep_live) {
  /* Sprite_DisableAll intentionally preserves the unique live Mirror portal.
   * A decoded neighbor must not clone that portal into every native area. */
  memset(g_ram+0xdd0,0,16);memset(g_ram+0xb00,0,8);
  memset(g_ram+0x1ef80,0,512);
 }
 WorldActorPool*pool=NULL;unsigned pools=0;
 for(unsigned blk=0;blk<4096;blk++) {
  if(!g_ram[0x1df80+blk]||(g_ram[0x1ef80+(blk>>3)]&(0x80>>(blk&7))))continue;
  for(unsigned attempt=0;attempt<2;attempt++) {
   unsigned actors=0,overlords=0;
   for(unsigned k=0;k<16;k++)actors+=g_ram[0xdd0+k]!=0;
   for(unsigned k=0;k<8;k++)overlords+=g_ram[0xb00+k]!=0;
   if(actors>=8||overlords>=6||attempt) {
    if(pools>=ZW_EXTRA_POOLS)return false;
    memcpy(pool?pool->ram:r->ram,g_ram,0x20000);
    WorldActorPool*p=reserve->free;if(!p)return false;
    reserve->free=p->next;p->next=NULL;
    if(pool)pool->next=p;else r->pools=p;
    pool=p;pools++;
    /* Reset native per-pool bookkeeping without resetting the authored map
     * or its shared loaded bits. No player or live portal is being reset. */
    g_ram[0x1b]=1;
    if(!call(0x09c22f,0x30,0,0,0))return false;
    g_ram[0x1b]=0;
    memset(g_ram+0x1d00,0,0x100);
   }
   wr16(0,blk);
   if(!call(0x09c739,0x30,0,0,0))return false;
   if(g_ram[0x1ef80+(blk>>3)]&(0x80>>(blk&7)))break;
   if(attempt)return false;
  }
 }
 memcpy(pool?pool->ram:r->ram,g_ram,0x20000);
 /* Native proximity loading now sees every authored spawn as resident,
  * including actors that live in another pool of this same area. */
 uint8_t loaded[512];memcpy(loaded,g_ram+0x1ef80,sizeof loaded);
 memcpy(r->ram+0x1ef80,loaded,sizeof loaded);
 for(WorldActorPool*p=r->pools;p;p=p->next)memcpy(p->ram+0x1ef80,loaded,sizeof loaded);
 memcpy(g_ram,r->ram,0x20000);r->populated=true;return true;
}
typedef struct Decode {unsigned id;WorldArea *area;PoolReserve*reserve;} Decode;
static void dungeon_read_topology(void) {
 if(dungeon_topology_ready)return;
 memset(dungeon_topology,0,sizeof dungeon_topology);
 for(unsigned id=0;id<ZD_ROOM_COUNT;id++) {
  const uint8_t*p=RomPtr(0x1f8000+id*3);
  unsigned address=p[0]|p[1]<<8|p[2]<<16;
  if(!(address&0x8000))continue;
  size_t size=0x10000-(address&0xffff);if(size>0x4000)size=0x4000;
  ZeldaDungeonParseTopology(RomPtr(address),size,&dungeon_topology[id]);
 }
 dungeon_topology_ready=true;
}
static unsigned dungeon_component(unsigned root,uint16_t members[ZD_ROOM_COUNT]) {
 dungeon_read_topology();
 if(root>=ZD_ROOM_COUNT||!dungeon_topology[root].valid)return 0;
 bool seen[ZD_ROOM_COUNT]={false};unsigned count=1;members[0]=(uint16_t)root;seen[root]=true;
 for(unsigned n=0;n<count;n++)for(unsigned direction=0;direction<4;direction++) {
  int next=ZeldaDungeonNeighbor(members[n],direction);
  if(next<0||seen[next]||!ZeldaDungeonRoomsConnect(members[n],&dungeon_topology[members[n]],
                                                (unsigned)next,&dungeon_topology[next]))continue;
  seen[next]=true;members[count++]=(uint16_t)next;
 }
 /* Prefer the original in-game map's floor membership when this room is
  * represented there. That also includes same-floor rooms reached by native
  * warp doors. Caves/unmapped interiors retain their reciprocal-door graph. */
 static const uint8_t map_bytes[14]={75,125,50,75,175,75,50,75,50,200,150,75,100,200};
 static const uint16_t floor_spec[14]={0x21,0x23,0x20,0x21,0x70,0x12,0x11,0x212,2,0x217,0x160,0x12,0x113,0x171};
 unsigned palace=rd16(0x40c);
 if(!(palace&1)&&palace/2<14) {
  palace/=2;int floor=ZeldaDungeonFloorOrdinal(g_ram[0xa4],floor_spec[palace],map_bytes[palace]/25);
  if(floor>=0) {
   const uint8_t*p=RomPtr(0x0af605+palace*2);
   const uint8_t*map=RomPtr(0x0a0000+(p[0]|p[1]<<8))+floor*25;
   bool mapped[ZD_ROOM_COUNT]={false};
   for(unsigned i=0;i<25;i++)if(map[i]!=15)mapped[map[i]]=true;
   unsigned marker=root==137?169:root==167?119:root==79?190:root;
   if(marker<ZD_ROOM_COUNT&&mapped[marker]) {
    unsigned n=0;memset(seen,0,sizeof seen);
    for(unsigned i=0;i<count;i++)if(members[i]==root||mapped[members[i]]){seen[members[i]]=true;members[n++]=members[i];}
    for(unsigned i=0;i<25;i++)if(map[i]!=15&&!seen[map[i]]){seen[map[i]]=true;members[n++]=map[i];}
    count=n;
   }
  }
 }
 return count;
}
static bool decode_dungeon_scope(void *opaque) {
 Decode*d=opaque;WorldArea*r=d->area;unsigned id=d->id;
 unsigned x=(id&15)*512,y=(id>>4)*512;
 g_ram[0x10]=7;g_ram[0x11]=g_ram[0xb0]=0;g_ram[0x1b]=1;
 wr16(0xa0,id);wr16(0x48e,id);wr16(0x22,x+128);wr16(0x20,y+128);
 wr16(0xe0,x);wr16(0xe2,x);wr16(0xe6,y);wr16(0xe8,y);
 /* Original complete room draw, tile/OBJ loaders and palette pipeline.
  * No frame, input, progression outcome or neighboring AI is advanced. */
 static const uint8_t animation[24]={
  0x5d,0x5d,0x5d,0x5d,0x5d,0x5d,0x5d,0x5f,0x5d,0x5f,0x5f,0x5e,
  0x5f,0x5e,0x5e,0x5d,0x5d,0x5e,0x5d,0x5d,0x5d,0x5d,0x5d,0x5d};
 unsigned theme=g_ram[0xaa1];if(theme>=24)return false;
 if(!call(0x02c57b,0x30,0,0,0)||
    !call(0x00d337,0x30,0,0,animation[theme])||
    !call(0x00e19b,0x30,0,0,0)||!call(0x02c630,0x30,0,0,0)||
    !call(0x01b8bf,0x30,0,0,0)||!call(0x028aef,0x30,0,0,0)||
    !call(0x09c114,0x30,0,0,0))return false;
 memcpy(g_ppu->vram+0x3b00,g_ram+0xa680,0x400);
 memcpy(r->ram,g_ram,sizeof r->ram);memcpy(r->tiles,g_ram+0x2000,sizeof r->tiles);
 memcpy(r->vram,g_ppu->vram,sizeof r->vram);memcpy(r->palette,g_ram+0xc300,sizeof r->palette);
 r->obsel=g_ppu->obsel;r->size=512;capture_background(r);return true;
}
static bool populate_scope(void*opaque) {
 Decode*d=opaque;memcpy(g_ram,d->area->ram,sizeof d->area->ram);
 return populate_native(d->area,true,d->reserve);
}
static bool decode_scope(void *opaque) {
 Decode *d=opaque;unsigned id=d->id;WorldArea *r=d->area;
 wr16(0x8a,id);wr16(0x40a,id);g_ram[0x10]=9;g_ram[0x11]=g_ram[0x1b]=0;
 g_ram[0xf3ca]=(uint8_t)(id&64);
 wr16(0x20,((id&63)>>3)*512+128);wr16(0x22,(id&7)*512+128);
 /* $00:D394's ROM ABI takes the graphics pack in Y (not A). The C
  * reference's parameter hides that distinction; Y=0 decoded castle art
  * into every neighbor's water/grass animation frames. */
 unsigned animation_pack=(id&63)==3||(id&63)==5||(id&63)==7?0x58:0x5a;
 if(!call(0x02e58b,0,0,0,0)||!call(0x00d394,0x30,0,0,animation_pack)||
    !call(0x00e19b,0x30,0,0,0)||
    !call(0x02eec5,0x30,0,0,0)||!call(0x02c5b2,0x30,0,0,0)||
    !call(0x02c692,0x30,0,0,0))return false;
 unsigned bg=RomPtr(0x00fd1c)[id],sp=g_ram[0xfd40+id];g_ram[0]=(uint8_t)sp;
 if(!call(0x0ed5a8,0x30,bg,id,0)||!call(0x0ed618,0x30,0,0,0))return false;
 /* The normal NMI uploads one 0x400-byte animation frame after the loader.
  * A decode scope does not advance a whole frame; publish that same first
  * frame explicitly rather than inheriting another area's water tiles. */
 memcpy(g_ppu->vram+0x3c00,g_ram+0xa680,0x400);
 wr16(0xe2,(id&7)*512+128);wr16(0xe8,((id&63)>>3)*512+128);
 /* Decode the original BG1 overlay and its NMI upload in this same isolated
  * machine. Pyramid/mountain color zero deliberately uses a black backdrop;
  * native subscreen color math supplies the pixels behind transparent BG2. */
 if(!call(0x02af1e,0x30,0,0,0)||!call(0x008d62,0x30,0,0,0))return false;
 g_ram[0x11]=0;
 if(!call(0x0bfe70,0x30,0,0,0))return false;
 capture_background(r);
 if(!call(0x09c499,0x30,0,0,0))return false;
 if(!populate_native(r,false,d->reserve))return false;
 memcpy(r->ram,g_ram,sizeof r->ram);
 memcpy(r->tiles,g_ram+0x2000,sizeof r->tiles);
 memcpy(r->vram,g_ppu->vram,sizeof r->vram);
 memcpy(r->palette,g_ram+0xc300,sizeof r->palette);
 r->obsel=g_ppu->obsel;
 return true;
}
static bool ensure(unsigned id) {
 id=owner(id);if(id>=ZW_AREAS)return false;
 if(id>=ZW_OUTDOOR_AREAS) {
  if(!areas[id])areas[id]=calloc(1,sizeof(WorldArea));
  WorldArea*r=areas[id];if(!r)return false;if(r->valid)return true;
  Decode d={id-ZW_OUTDOOR_AREAS,r,NULL};
  uint64_t before=SDL_GetPerformanceCounter();
  bool ok=RtlGuestScopeRun(decode_dungeon_scope,&d,2000000);
  decode_ms+=(SDL_GetPerformanceCounter()-before)*1000.0/SDL_GetPerformanceFrequency();
  if(ok){r->valid=r->dirty=r->populated=true;decoded++;}else failures++;
  return ok;
 }
 if(!areas[id])areas[id]=calloc(1,sizeof(WorldArea));
 WorldArea *r=areas[id];if(!r)return false;
 bool refresh_live=false;
 /* Story phases select different original map/actor rosters. A resident
  * area must reload those native inputs when activated in the new phase,
  * rather than retaining an earlier prologue/escape roster indefinitely. */
 if(r->valid&&r->ram[0xf3c5]!=g_ram[0xf3c5]) {
  refresh_live=!RtlGuestScopeActive()&&playable()&&native_area()==id;
  free_pools(r);r->valid=r->populated=false;r->piece_count=0;
 }
 if(r->valid)return true;
 r->size=area_size(id);PoolReserve reserve;Decode d={id,r,&reserve};
 uint64_t before=SDL_GetPerformanceCounter();
 free_pools(r);
 bool ok=prepare_reserve(&reserve);
 if(ok)ok=RtlGuestScopeRun(decode_scope,&d,2000000);
 release_reserve(&reserve);
 if(!ok){free_pools(r);r->populated=false;}
 decode_ms+=(SDL_GetPerformanceCounter()-before)*1000.0/SDL_GetPerformanceFrequency();
 if(ok){r->valid=r->dirty=true;decoded++;if(refresh_live&&!adopt_area(id,false)){failures++;return false;}}else failures++;
 return ok;
}
static void collect_oam(WorldArea *r,WorldPiece*pieces,unsigned*count,int scroll_x,int scroll_y) {
 static const uint8_t sizes[8][2]={{8,16},{8,32},{8,64},{16,32},{16,64},{32,64},{16,32},{16,32}};
 for(unsigned i=0;i<128&&*count<1024;i++) {
  unsigned off=0x800+i*4,ext=g_ram[0xa20+i];
  if(g_ram[off+1]>=224)continue;
  int x=g_ram[off]|((ext&1)<<8);if(x>=256)x-=512;
  unsigned size=sizes[(r->obsel>>5)&7][(ext>>1)&1];
  /* Native Link blinking hides OBJ pieces in the nonvisible 9-bit X range.
   * Do not reinterpret those markers as actors 256px to the left of Link. */
  if(x+(int)size<=0)continue;
  WorldPiece*p=&pieces[(*count)++];
  p->x=(int16_t)(scroll_x+x);p->y=(int16_t)(scroll_y+g_ram[off+1]);
  p->tile=g_ram[off+2];p->flags=g_ram[off+3];p->size=(uint8_t)size;
 }
}
static void collect_pieces(WorldArea *r,int scroll_x,int scroll_y) {
 collect_oam(r,sim_pool?sim_pool->pieces:r->pieces,
   sim_pool?&sim_pool->piece_count:&r->piece_count,scroll_x,scroll_y);
}
void ZeldaWorldLinkBegin(void) {
 if(RtlGuestScopeActive()||link_projection||active_world<0||
    !projected_scene())return;
 WorldArea*r=native_area()<ZW_AREAS?areas[native_area()]:NULL;if(!r)return;
 live_piece_count=0;collect_oam(r,live_pieces,&live_piece_count,rd16(0xe2),rd16(0xe8));
 memcpy(link_native_oam,g_ram+0x800,sizeof link_native_oam);
 memcpy(link_allocator,g_ram+0xfe0,sizeof link_allocator);memcpy(link_pointer,g_ram+0x90,sizeof link_pointer);
 for(unsigned i=0;i<4;i++)link_scroll[i]=rd16(scroll_offsets[i]);
 /* Link's native OAM routine clips individual body pieces at the 256px
  * screen edges. Draw him in a centered native view, just like world actors,
  * before projecting the resulting pieces into the expanded scene. */
 wr16(0xe0,rd16(0x22)-128);wr16(0xe2,rd16(0x22)-128);
 int draw_y=ZeldaWorldFollowY(rd16(0x20),rd16(0x24),1);
 wr16(0xe6,draw_y-112);wr16(0xe8,draw_y-112);
 for(unsigned i=0;i<128;i++)g_ram[0x801+i*4]=0xf0;
 memset(g_ram+0xa20,0,128);
 link_projection=true;
}
void ZeldaWorldLinkEnd(void) {
 if(!link_projection||RtlGuestScopeActive())return;
 WorldArea*r=native_area()<ZW_AREAS?areas[native_area()]:NULL;
 if(r)collect_oam(r,live_pieces,&live_piece_count,rd16(0xe2),rd16(0xe8));
 memcpy(g_ram+0x800,link_native_oam,sizeof link_native_oam);
 memcpy(g_ram+0xfe0,link_allocator,sizeof link_allocator);memcpy(g_ram+0x90,link_pointer,sizeof link_pointer);
 for(unsigned i=0;i<4;i++)wr16(scroll_offsets[i],link_scroll[i]);
 link_projection=false;link_projected=live_pieces_valid=true;
}
static void clear_projected_oam(void) {
 for(unsigned i=0;i<128;i++)g_ram[0x801+i*4]=0xf0;
 memset(g_ram+0xa20,0,128);memcpy(g_ram+0xfe0,RomPtr(0x0683c7),12);
}
static void finish_projected_weapon(void) {
 if(projected_weapon>=0&&projected_arrow&&g_ram[0xc4a+projected_weapon]==10) {
  unsigned j=g_ram[0x3a9+projected_weapon];
  if(j<16)arrow_targets[projected_weapon]=(ArrowTarget){(uint16_t)live_area,0,(uint8_t)j,
    g_ram[0xe20+j],1,(uint16_t)(g_ram[0xbc0+j*2]|g_ram[0xbc1+j*2]<<8)};
 }
 projected_weapon=-1;projected_arrow=false;
}
void ZeldaWorldAncillaBegin(void) {
 if(!live_projection||RtlGuestScopeActive())return;
 if(weapon_projection&&live_area<ZW_OUTDOOR_AREAS)wr16(0x8a,weapon_source_area);
 finish_projected_weapon();
 restore_mirrored_actor();
 WorldArea*r=areas[live_area];if(!r)return;
 if(weapon_projection)collect_oam(r,weapon_pieces,&weapon_piece_count,weapon_scroll_x,weapon_scroll_y);
 else {
  memcpy(live_native_oam,g_ram+0x800,sizeof live_native_oam);
  memcpy(weapon_oam_allocator,g_ram+0xfe0,sizeof weapon_oam_allocator);
  memcpy(weapon_oam_pointer,g_ram+0x90,sizeof weapon_oam_pointer);
  for(unsigned i=0;i<4;i++)weapon_adjusted_scroll[i]=rd16(0x11e + i*2);
  weapon_player_area=rd16(0x700);weapon_area_bound=rd16(0x716);weapon_source_area=rd16(0x8a);
  weapon_projection=true;
 }
 wr16(0x700,weapon_player_area);wr16(0x716,weapon_area_bound);
 unsigned k=g_ram[0xfa0];if(k>=10)return;
 projected_weapon=(int)k;projected_arrow=k<5&&g_ram[0xc4a+k]==9;
 if(k<5) {
  ArrowTarget*t=&arrow_targets[k];
  if(g_ram[0xc4a+k]!=10)memset(t,0,sizeof(*t));
  else if(t->valid) {
   uint8_t*p=target_ram(t);
   bool matches=area_world(t->area)==active_world&&p&&p[0xe20+t->slot]==t->type&&
     (p[0xbc0+t->slot*2]|p[0xbc1+t->slot*2]<<8)==t->spawn;
   if(p!=g_ram||!matches) {
    read_actor(&mirrored_actor,g_ram,t->slot);mirrored_slot=t->slot;
    if(matches){NativeActor a;read_actor(&a,p,t->slot);write_actor(g_ram,t->slot,&a);}
    else g_ram[0xdd0+t->slot]=0;
   }
  }
 }
 int x=g_ram[0xc04+k]|g_ram[0xc18+k]<<8,y=g_ram[0xbfa+k]|g_ram[0xc0e + k]<<8;
 if(playable()&&world_projectile(g_ram[0xc4a+k])&&x<ZW_WORLD&&y<ZW_WORLD&&!use_world_collision(x,y,active_world))failures++;
 /* Authored bomb-wall/rock callers update the area's native SRAM event
  * byte after RevealSecret returns. Keep that original caller in the
  * projectile's physical area, then restore Link before the next actor. */
 if(playable()&&world_projectile(g_ram[0xc4a+k])&&x<ZW_WORLD&&y<ZW_WORLD)
  wr16(0x8a,owner(ZeldaWorldCell(x,y,(unsigned)active_world)));
 weapon_scroll_x=x-128;weapon_scroll_y=y-112;
 /* Medallion particles include native screen-space coordinates; their
  * ancilla X/Y fields are not necessarily positions (Quake leaves them 0).
  * Keep that native view as the origin of the projected effect pieces. */
 if(g_ram[0xc4a+k]==24||g_ram[0xc4a+k]==25||g_ram[0xc4a+k]==28) {
  weapon_scroll_x=live_scroll[1];weapon_scroll_y=live_scroll[3];
 }
 wr16(0xe0,weapon_scroll_x);wr16(0xe2,weapon_scroll_x);wr16(0xe6,weapon_scroll_y);wr16(0xe8,weapon_scroll_y);
 wr16(0x11e,weapon_scroll_x);wr16(0x120,weapon_scroll_x);wr16(0x122,weapon_scroll_y);wr16(0x124,weapon_scroll_y);
 clear_projected_oam();
 if((playable()||dungeon_playable())&&other_projectile(g_ram[0xc4a+k])) {
  memcpy(other_weapon_image[k],g_ram,sizeof g_ram);other_weapon_mask|=(uint16_t)(1u<<k);
 }
}
void ZeldaWorldAncillasEnd(void) {
 if(!weapon_projection||RtlGuestScopeActive())return;
 if(live_area<ZW_OUTDOOR_AREAS)wr16(0x8a,weapon_source_area);
 finish_projected_weapon();
 restore_mirrored_actor();
 collect_oam(areas[live_area],weapon_pieces,&weapon_piece_count,weapon_scroll_x,weapon_scroll_y);
 wr16(0xe0,live_scroll[0]);wr16(0xe2,live_scroll[1]);wr16(0xe6,live_scroll[2]);wr16(0xe8,live_scroll[3]);
 memcpy(g_ram+0x800,live_native_oam,sizeof live_native_oam);
 memcpy(g_ram+0xfe0,weapon_oam_allocator,sizeof weapon_oam_allocator);
 memcpy(g_ram+0x90,weapon_oam_pointer,sizeof weapon_oam_pointer);
 for(unsigned i=0;i<4;i++)wr16(0x11e + i*2,weapon_adjusted_scroll[i]);
 wr16(0x700,weapon_player_area);wr16(0x716,weapon_area_bound);
 sim_scroll_x=live_scroll[1];sim_scroll_y=live_scroll[3];weapon_projection=false;
 if(playable()&&live_area<ZW_OUTDOOR_AREAS)use_area_collision(live_area);else collision_window=false;
}
void ZeldaWorldActorBegin(void) {
 if(!RtlGuestScopeActive())ZeldaWorldAncillasEnd();
 WorldArea*r=RtlGuestScopeActive()?sim_area:live_projection?areas[live_area]:NULL;
 if(!r)return;
 if(live_projection&&!RtlGuestScopeActive()&&live_first_actor) {
  collect_oam(r,live_pieces,&live_piece_count,sim_scroll_x,sim_scroll_y);
  memcpy(live_native_oam,g_ram+0x800,sizeof live_native_oam);live_first_actor=false;
 }else collect_pieces(r,sim_scroll_x,sim_scroll_y);
 unsigned k=g_ram[0xfa0]&15;
 int x=g_ram[0xd10+k]|g_ram[0xd30+k]<<8,y=g_ram[0xd00+k]|g_ram[0xd20+k]<<8;
 if(g_ram[0xdd0+k]&&!g_ram[0x1b]&&playable()&&x<ZW_WORLD&&y<ZW_WORLD&&
    !use_world_collision(x,y,RtlGuestScopeActive()?rd16(0x8a)&64:active_world)) {
  fprintf(stderr,"World actor terrain missing: slot=%u type=%u state=%u x=%d y=%d world=%d scoped=%d\n",k,g_ram[0xe20+k],g_ram[0xdd0+k],x,y,RtlGuestScopeActive()?rd16(0x8a)&64:active_world,RtlGuestScopeActive());failures++;
 }
 /* Guard sight probes use native view rejection as their lifetime limit.
  * They must stay in their parent's view: centering on the probe itself
  * makes that rejection impossible and lets invisible probes live forever. */
 unsigned parent=g_ram[0xdb0+k];
 if(g_ram[0xe20+k]==0x41&&parent&&parent<=16) {
  parent--;x=g_ram[0xd10+parent]|g_ram[0xd30+parent]<<8;y=g_ram[0xd00+parent]|g_ram[0xd20+parent]<<8;
 }
 sim_scroll_x=x-128;sim_scroll_y=y-112;
 wr16(0xe2,sim_scroll_x);wr16(0xe8,sim_scroll_y);wr16(0xe0,sim_scroll_x);wr16(0xe6,sim_scroll_y);
 /* The original outer Sprite_Main owns native return/skip contracts. Only
  * the projection changes for each actor, so native off-screen culling does
  * not kill or pause a distant actor merely because Link is elsewhere. */
 clear_projected_oam();
 actor_hooks++;
}
void ZeldaWorldSpritesEnd(void) {
 if(!live_projection||RtlGuestScopeActive())return;
 ZeldaWorldAncillasEnd();
 collect_pieces(areas[live_area],sim_scroll_x,sim_scroll_y);
 wr16(0xe0,live_scroll[0]);wr16(0xe2,live_scroll[1]);wr16(0xe6,live_scroll[2]);wr16(0xe8,live_scroll[3]);
 memcpy(g_ram+0x800,live_native_oam,sizeof live_native_oam);
 if(live_area<ZW_OUTDOOR_AREAS&&playable())use_area_collision(live_area);
 areas[live_area]->ticks++;
 live_projection=false;live_pieces_valid=true;
 live_simulated_area=(int)live_area;
 if(interaction_context_changed&&playable())restore_geographic_context();
}
void ZeldaWorldInteractionBegin(void) {
 unsigned k=g_ram[0xfa0]&15;uint16_t type=(uint16_t)g_ram[0xe20+k]+1;
 if(RtlGuestScopeActive()) {if(sim_area)sim_interactive[k]=type;}
 else if(live_projection&&live_area<ZW_AREAS&&areas[live_area])areas[live_area]->interactive[k]=type;
}
void ZeldaWorldItemReceiptBegin(void) {
 ZeldaWorldInteractionBegin();
 if(RtlGuestScopeActive()&&sim_area)sim_event_requested=true;
}
void ZeldaWorldSecretBegin(void) {
 if(!playable()||!collision_window||secret_context.active)return;
 unsigned pos=g_cpu.X;if(pos>=8192||(pos&1))return;
 int wx=collision_x+(int)((pos&127)/2)*16,wy=collision_y+(int)(pos/128)*16;
 if(wx<0||wx>=ZW_WORLD||wy<0||wy>=ZW_WORLD)return;
 unsigned id=owner(ZeldaWorldCell(wx,wy,(unsigned)collision_world));
 secret_context.active=true;secret_context.area=rd16(0x8a);
 secret_context.pos=(uint16_t)pos;secret_context.stack=g_cpu.S;
 /* ROM-authored secrets are indexed in their canonical native area, while
  * the caller will still write its original stitched-window tile afterward. */
 wr16(0x8a,id);g_cpu.X=(uint16_t)(((wy-area_y(id))/16*64+(wx-area_x(id))/16)*2);
}
void ZeldaWorldSecretEnd(void) {
 if(!secret_context.active||g_cpu.S!=secret_context.stack)return;
 wr16(0x8a,secret_context.area);wr16(4,secret_context.pos);g_cpu.X=secret_context.pos;
 secret_context.active=false;
}
static void canonical_puzzle_begin(unsigned id,bool peg) {
 if(RtlGuestScopeActive()&&sim_area){ZeldaWorldInteractionBegin();sim_event_requested=true;}
 if(!playable()||!collision_window||puzzle_context.active||id>=ZW_OUTDOOR_AREAS||!areas[id])return;
 puzzle_context=(NativePuzzleContext){true,peg,g_cpu.S,rd16(0x8a),g_cpu.X,collision_x,collision_y,collision_world,collision_extent};
 int wx=collision_x+(int)((g_cpu.X&127)/2)*16,wy=collision_y+(int)(g_cpu.X/128)*16;
 use_area_collision(id);wr16(0x8a,id);
 if(peg)g_cpu.X=(uint16_t)(((wy-area_y(id))/16*64+(wx-area_x(id))/16)*2);
}
void ZeldaWorldPegBegin(void) {
 if(!playable()||!collision_window||g_cpu.X>=8192||(g_cpu.X&1))return;
 int x=collision_x+(int)((g_cpu.X&127)/2)*16,y=collision_y+(int)(g_cpu.X/128)*16;
 unsigned id=owner(ZeldaWorldCell(x,y,(unsigned)collision_world));
 if(id==7||id==98)canonical_puzzle_begin(id,true);
}
void ZeldaWorldWeathervaneBegin(void){canonical_puzzle_begin(24,false);}
void ZeldaWorldGargoyleBegin(void){canonical_puzzle_begin(88,false);}
void ZeldaWorldPyramidBegin(void){canonical_puzzle_begin(91,false);}
void ZeldaWorldPuzzleEnd(void) {
 if(!puzzle_context.active||g_cpu.S!=puzzle_context.stack)return;
 NativePuzzleContext saved=puzzle_context;puzzle_context.active=false;
 commit_collision();
 if(saved.extent==64)use_world_collision(saved.x+512,saved.y+512,saved.world);
 else use_area_collision(owner((unsigned)(saved.y/512*8+saved.x/512+saved.world)));
 wr16(0x8a,saved.area);
 if(saved.peg){g_cpu.X=saved.pos;wr16(4,saved.pos);}
}
void ZeldaWorldDungeonTileBegin(void) {
 if(!dungeon_playable()||dungeon_sample.active||(!weapon_projection&&!replaying_weapon))return;
 unsigned x=rd16(2),y=rd16(0),room=x<8192&&y<10240?(y/512)*16+x/512:ZD_ROOM_COUNT;
 if(room==rd16(0x48e))return;
 unsigned index=((y&0x1f8)<<3)+((x&0x1ff)>>3)+((g_cpu.A&255)>=1?0x1000:0);
 WorldArea*r=room<ZD_ROOM_COUNT&&dungeon_collision_rooms[room]?areas[ZW_OUTDOOR_AREAS+room]:NULL;
#if SNESRECOMP_TRACE
 static unsigned traces;
 if(traces++<32&&getenv("ZELDA_WORLD_TRACE_DUNGEON_TILES"))
  fprintf(stderr,"World dungeon tile: x=%u y=%u floor=%u live=%u room=%u index=%u original=%u cached=%u member=%u\n",
   x,y,g_cpu.A&255,rd16(0x48e),room,index,g_ram[0x12000+index],r&&r->valid?r->ram[0x12000+index]:1,room<ZD_ROOM_COUNT?dungeon_collision_rooms[room]:0);
#endif
 dungeon_sample=(NativeDungeonSample){true,g_cpu.S,(uint16_t)index,g_ram[0x12000+index]};
 /* The native sampler masks coordinates to512px. Substitute only its one
  * requested attribute, preserving the original floor/slope/collision code
  * and restoring the active room before the next native operation. */
 g_ram[0x12000+index]=r&&r->valid?r->ram[0x12000+index]:1;
}
void ZeldaWorldDungeonTileEnd(void) {
 if(!dungeon_sample.active||g_cpu.S!=dungeon_sample.stack)return;
 g_ram[0x12000+dungeon_sample.index]=dungeon_sample.original;dungeon_sample.active=false;
}
static void world_pc_hook(uint32_t pc,int m,int x) {
 if(previous_pc_hook)previous_pc_hook(pc,m,x);
 pc&=0x7fffff;
 if(pc==0x0da18e)ZeldaWorldLinkBegin();
 if(pc==0x0daac2)ZeldaWorldLinkEnd();
 /* Entrance-table positions belong to the canonical native area, unlike
  * Link's movable collision window. Restore that coordinate system after
  * Link_Main, before the original cave/door lookup and persistent writes. */
 if(pc==0x1bbbf4)ZeldaWorldEntranceBegin();
 if(pc==0x099dd3)ZeldaWorldSpawnBegin();
 if(pc==0x02bb90)ZeldaWorldSpawnEnd();
 if(pc==0x08fa2d)ZeldaWorldHookshotBounds();
 if(pc==0x0684e2)ZeldaWorldActorBegin();
 if(pc==0x02a9c4)ZeldaWorldTransitionBegin();
 if(pc==0x068328)ZeldaWorldTransitionEnd();
 if(pc==0x06d13c)ZeldaWorldRewardBegin();
 if(pc==0x0683c1)ZeldaWorldSpritesEnd();
 if(pc==0x088287)ZeldaWorldBombDamageBegin();
 if(pc==0x06ec5c)ZeldaWorldMedallionBegin();
 if(pc==0x05e1a7||pc==0x05e1f0||pc==0x05e219||pc==0x05fa8e)ZeldaWorldInteractionBegin();
 if(pc==0x0799ad)ZeldaWorldItemReceiptBegin();
 if(pc==0x1bc8a4)ZeldaWorldSecretBegin();
 if(pc==0x1bb860)ZeldaWorldPitBegin();
 if(pc==0x1bc939||pc==0x1bc942)ZeldaWorldSecretEnd();
 if(pc==0x0edd67)ZeldaWorldPegBegin();
 if(pc==0x1bc21d)ZeldaWorldWeathervaneBegin();
 if(pc==0x1bc264)ZeldaWorldGargoyleBegin();
 if(pc==0x1bc2a7)ZeldaWorldPyramidBegin();
 if(pc==0x0eddb4||pc==0x0eddc3||pc==0x0eddfb||pc==0x1bc263||pc==0x1bc2a6||pc==0x1bc2f8)ZeldaWorldPuzzleEnd();
 if(pc==0x06e886)ZeldaWorldDungeonTileBegin();
 if(pc==0x06e8be||pc==0x06e8d5)ZeldaWorldDungeonTileEnd();
 if(pc==0x08833c)ZeldaWorldAncillaBegin();
 if(pc==0x08824c)ZeldaWorldAncillasEnd();
 if(pc==0x088d68)ZeldaWorldProjectileCollisionBegin();
 if(pc==0x088da1||pc==0x088ddd||pc==0x088dea||pc==0x088e72||pc==0x088e74||
    pc==0x08e23c||pc==0x08e2c7||pc==0x08e2c9)ZeldaWorldProjectileCollisionEnd();
}
void ZeldaWorldSpawnBegin(void) {
 if(spawn_view||live_projection||RtlGuestScopeActive()||!playable())return;
 /* The ice rod rejects a newly created shot outside the native viewport.
  * Center that creation view on Link, then restore before the real camera
  * operates. Collision still uses the stitched native terrain window. */
 spawn_scroll_x=rd16(0xe2);spawn_scroll_y=rd16(0xe8);spawn_view=true;
 wr16(0xe2,rd16(0x22)-128);wr16(0xe8,rd16(0x20)-112);
}
void ZeldaWorldSpawnEnd(void) {
 if(!spawn_view||RtlGuestScopeActive())return;
 wr16(0xe2,spawn_scroll_x);wr16(0xe8,spawn_scroll_y);spawn_view=false;
}
void ZeldaWorldHookshotBounds(void) {
 if(!playable()||(!replaying_weapon&&!weapon_projection))return;
 unsigned k=g_ram[0xfa0];if(k>=10||g_ram[0xc4a+k]!=31)return;
 unsigned x=g_ram[0xc04+k]|g_ram[0xc18+k]<<8,y=g_ram[0xbfa+k]|g_ram[0xc0e + k]<<8;
 if(x>=ZW_WORLD||y>=ZW_WORLD)return;
 unsigned cell=(y/512)*8+x/512;
 /* The original hookshot compares its post-movement tip to a ROM area
  * origin, independently of its tile collision window. Select that tip's
  * native area for this weapon only; Link's routing fields are restored. */
 wr16(0x700,cell*2);wr16(0x716,area_size(owner(cell))-16);
}
void ZeldaWorldProjectileCollisionEnd(void) {
 if(!(g_cpu.P&1))return;
 if(RtlGuestScopeActive()) {if(replaying_weapon)replayed_weapon_hit=true;return;}
 unsigned k=g_ram[0xfa0];
 if(k<10&&(other_weapon_mask&(1u<<k)))other_weapon_resolved|=(uint16_t)(1u<<k);
}
void ZeldaWorldEntranceBegin(void) {
 if(playable()&&!RtlGuestScopeActive())use_area_collision(owner(rd16(0x8a)));
}
void ZeldaWorldPitBegin(void) {
 if(!enabled||RtlGuestScopeActive()||g_ram[0x1b]||rd16(0x8a)>=ZW_OUTDOOR_AREAS)return;
 /* Falling has already converted Link's Y to the original camera's entry
  * row. The ROM hole table is indexed relative to its canonical area, not
  * the stitched collision window that detected the pit. Native routing and
  * the intentional fallback for an unknown hole remain authoritative. */
 use_area_collision(owner(rd16(0x8a)));
}
void ZeldaWorldProjectileCollisionBegin(void) {
 if(RtlGuestScopeActive()||!live_projection||(!playable()&&!dungeon_playable()))return;
 unsigned k=g_ram[0xfa0];if(k>=5||g_ram[0xc4a+k]!=9)return;
 /* This is the original arrow's exact post-movement collision phase. The
  * deferred pass does not move it, spend ammo or advance its timer again. */
 memcpy(arrow_collision_image[k],g_ram,sizeof arrow_collision_image[k]);
 arrow_collision_mask|=(uint16_t)(1u<<k);
}
void ZeldaWorldBombDamageBegin(void) {
 if(RtlGuestScopeActive()||(!playable()&&!dungeon_playable()))return;
 unsigned k=g_ram[0xfa0];if(k>=10||g_ram[0xc4a+k]!=7)return;
 /* Capture the exact native damage phase, before its fuse/animation changes.
  * Neighbor pools reuse only the enemy damage routine. The live bomb's
  * movement, fuse, inventory cost, terrain and player damage still run once. */
 memcpy(bomb_damage_image[k],g_ram,sizeof bomb_damage_image[k]);bomb_damage_mask|=(uint16_t)(1u<<k);
}
void ZeldaWorldMedallionBegin(void) {
 if(RtlGuestScopeActive()||(!playable()&&!dungeon_playable()))return;
 unsigned k=g_cpu.X&255;if(k>=10)return;
 unsigned type=g_ram[0xc4a+k];if(type!=24&&type!=25&&type!=28)return;
 memcpy(medallion_image,g_ram,sizeof medallion_image);medallion_slot=k;medallion_pending=true;
}
void ZeldaWorldRewardBegin(void) {
 if(!sim_area||!RtlGuestScopeActive())return;
 unsigned k=g_ram[0xfa0]&15,type=g_ram[0xe20+k];
 /* Ordinary absorbables only. NPC item receipts, big keys and quest
  * presentation require their own native routing, not an inventory write. */
 if(type>=0xd8&&type<0xe5)sim_reward=true;
}
void ZeldaWorldTransitionBegin(void) {
 if(!playable()||RtlGuestScopeActive()||held_transition_velocity)return;
 held_vx=g_ram[0x31];held_vy=g_ram[0x30];held_transition_velocity=true;
 /* Link has already moved and the camera has run. Bypass only the ordinary
  * velocity-gated edge checks; the original special-area router still runs.
  * Sprite_Main receives the real velocity again before it executes. */
 g_ram[0x30]=g_ram[0x31]=0;wr16(0x416,0);
}
/* Reuse the resident room's actor state once the original door loader has
 * installed that room. Copy actor/overlord fields, never transition controls,
 * player weapons, puzzle state, keys or the native loader's room metadata. */
static bool dungeon_restore_actors(unsigned id) {
 WorldArea*r=id<ZW_AREAS?areas[id]:NULL;
 if(!r||!r->valid||!r->populated||r->ram[0xa4]!=g_ram[0xa4]||
    r->ram[0xaa1]!=g_ram[0xaa1]||r->ram[0x40c]!=g_ram[0x40c])return false;
 memcpy(g_ram+0xb00,r->ram+0xb00,0x58);
 for(unsigned k=0;k<16;k++){NativeActor actor;read_actor(&actor,r->ram,k);write_actor(g_ram,k,&actor);}
 memcpy(g_ram+0x1f800,r->ram+0x1f800,0x800);
 return true;
}
void ZeldaWorldTransitionEnd(void) {
 if(RtlGuestScopeActive())return;
 if(held_transition_velocity){g_ram[0x30]=held_vy;g_ram[0x31]=held_vx;held_transition_velocity=false;}
 if(live_projection||!projected_scene())return;
 if(playable())select_interaction_context();
 if(dungeon_playable()||(projected_dungeon()&&g_ram[0x10]==7&&g_ram[0x11]<=2)) {
  unsigned next=native_area();
  if(active_world==ZW_OUTDOOR_AREAS&&last_area>=ZW_OUTDOOR_AREAS&&next<ZW_AREAS&&next!=(unsigned)last_area&&rd16(0xa0)==rd16(0x48e)) {
   dungeon_read_topology();
   if(ZeldaDungeonRoomsConnect((unsigned)last_area-ZW_OUTDOOR_AREAS,&dungeon_topology[last_area-ZW_OUTDOOR_AREAS],
       next-ZW_OUTDOOR_AREAS,&dungeon_topology[next-ZW_OUTDOOR_AREAS])&&dungeon_restore_actors(next)) {
    last_area=(int)next;handoffs++;
   }
  }
 }
 live_area=native_area();if(live_area>=ZW_AREAS)return;WorldArea*r=areas[live_area];if(!r||!r->valid)return;
 live_scroll[0]=rd16(0xe0);live_scroll[1]=rd16(0xe2);live_scroll[2]=rd16(0xe6);live_scroll[3]=rd16(0xe8);
 sim_scroll_x=live_scroll[1];sim_scroll_y=live_scroll[3];
 r->piece_count=live_piece_count=0;live_first_actor=live_projection=true;
 weapon_piece_count=0;weapon_projection=false;
 if(live_area<ZW_OUTDOOR_AREAS&&!outdoor_iris()&&!outdoor_walk())use_area_collision(live_area);
}
/* Only these native player effects cross a neighbor transaction. Native
 * Sprite_Main owns enemy AI, sword hitboxes, damage/recoil and hit timers;
 * its camera, OAM allocator and frame counters remain area-local. Player
 * weapons are global and must not advance once for every neighboring area. */
static const uint16_t combat_effects[]={0x27,0x28,0x46,0x4d,0x2e3,0x31f,0x360,0x373};
typedef struct Tick {
 unsigned id;int player_x,player_y;
 WorldActorPool *pool;
 uint8_t player[0x60],action[0xb0],progress[0x1000],effect[sizeof combat_effects/sizeof *combat_effects];
 uint8_t frame,player_floor,freeze,sfx[3],rewards[0x1a];bool reward,deferred;
 uint16_t arrows,arrow_results;
 NativeWeapon weapons[5];ArrowTarget targets[5];
} Tick;
static bool tick_scope(void *opaque) {
 Tick*t=opaque;WorldArea*r=areas[t->id];
 memcpy(g_ram,t->pool?t->pool->ram:r->ram,sizeof r->ram);
 memcpy(g_ram+0x2000,r->tiles,sizeof r->tiles);
 memset(g_ram+0x1ef80,0xff,512);
 memcpy(g_ppu->vram,r->vram,sizeof r->vram);memcpy(g_ppu->cgram,r->palette,sizeof r->palette);
 memcpy(g_ram+0xf000,t->progress,sizeof t->progress);memcpy(g_ram+0x20,t->player,sizeof t->player);
 memcpy(g_ram+0x2d0,t->action,sizeof t->action);
 if(t->id>=ZW_OUTDOOR_AREAS)g_ram[0xee]=t->player_floor;
 g_ram[0x10]=t->id>=ZW_OUTDOOR_AREAS?7:9;g_ram[0x1b]=t->id>=ZW_OUTDOOR_AREAS;g_ram[0x11]=0;g_ram[0xfc1]=t->freeze;g_ram[0x1a]=t->frame;
 g_ram[0x15]=g_ram[0x16]=g_ram[0x17]=g_ram[0x18]=0;
 memset(g_ram+0xf0,0,10);
 /* Ancillas belong to the live player, including across an area handoff.
  * Do not run stale copies inherited when this area's loader was called. */
 memset(g_ram+0xc4a,0,10);
 g_ram[0xf3cc]=0;
 int ax=area_x(t->id),ay=area_y(t->id);
 if(t->id<ZW_OUTDOOR_AREAS){wr16(0x708,ay);wr16(0x70c,ax>>3);wr16(0x70a,r->size-16);wr16(0x70e,(r->size-16)>>3);}
 wr16(0x22,t->player_x);wr16(0x20,t->player_y);
 if(t->pool)t->pool->piece_count=0;else r->piece_count=0;
 sim_scroll_x=ax;sim_scroll_y=ay;
 wr16(0xe2,ax);wr16(0xe8,ay);wr16(0xe0,ax);wr16(0xe6,ay);
 wr16(0x11e,ax);wr16(0x120,ax);wr16(0x122,ay);wr16(0x124,ay);
 for(unsigned k=0;k<5;k++)if(t->arrows&(1u<<k)) {
  const uint8_t*p=arrow_collision_image[k];NativeWeapon weapon;read_weapon(&weapon,p,k);write_weapon(g_ram,k,&weapon);
  g_ram[0xfa0]=(uint8_t)k;
  int x=g_ram[0xc04+k]|g_ram[0xc18+k]<<8,y=g_ram[0xbfa+k]|g_ram[0xc0e + k]<<8;
  wr16(0xe0,x-128);wr16(0xe2,x-128);wr16(0xe6,y-112);wr16(0xe8,y-112);
  wr16(0x11e,x-128);wr16(0x120,x-128);wr16(0x122,y-112);wr16(0x124,y-112);
  if(!call(0x088d68,0x30,0,k,0))return false;
  bool hit=(g_cpu.P&1)!=0;unsigned j=g_cpu.Y&255;
  if(hit) {
   if(j>=16)return false;
   ArrowTarget target={(uint16_t)t->id,0,(uint8_t)j,g_ram[0xe20+j],1,
     (uint16_t)(g_ram[0xbc0+j*2]|g_ram[0xbc1+j*2]<<8)};
   for(WorldActorPool*q=r->pools;q;q=q->next){target.pool++;if(q==t->pool)break;}
   if(!t->pool)target.pool=0;
   /* Continue after the arrow's original JSR, with its native result flags
    * and Y target. This owns attachment/deflection behavior and lifetimes. */
   if(!call(0x08a16e,g_cpu.P,g_cpu.A,g_cpu.X,g_cpu.Y))return false;
   t->targets[k]=target;
  }
  if(hit||g_ram[0xc4a+k]!=9) {
   read_weapon(&t->weapons[k],g_ram,k);t->arrow_results|=(uint16_t)(1u<<k);
  }
  g_ram[0xc4a+k]=0;
 }
 wr16(0xe2,ax);wr16(0xe8,ay);wr16(0xe0,ax);wr16(0xe6,ay);
 wr16(0x11e,ax);wr16(0x120,ax);wr16(0x122,ay);wr16(0x124,ay);
 for(unsigned k=0;k<10;k++)if(bomb_damage_mask&(1u<<k)) {
  const uint8_t*p=bomb_damage_image[k];
  memcpy(g_ram+0x280,p+0x280,0x32);memcpy(g_ram+0x380,p+0x380,0x70);
  memcpy(g_ram+0xbf0,p+0xbf0,0xaa);g_ram[0xfa0]=(uint8_t)k;
  if(!call(0x088287,0x30,0,k,0))return false;
 }
 memset(g_ram+0xc4a,0,10);
 if(!call(0x00841e,0x30,0,0,0))return false;
 if(!call(0x068328,0x30,0,0,0))return false;
 collect_pieces(r,sim_scroll_x,sim_scroll_y);
 /* An actor requesting a dialogue/item/cutscene must resume in the live
  * machine. Keep its pre-tick context until the interaction selector can
  * promote it; publishing only its advanced AI would lose the real event. */
 if(t->id<ZW_OUTDOOR_AREAS&&(sim_event_requested||g_ram[0x10]!=9||g_ram[0x11])){t->deferred=true;return false;}
 for(unsigned i=0;i<sizeof combat_effects/sizeof *combat_effects;i++)t->effect[i]=g_ram[combat_effects[i]];
 memcpy(t->sfx,g_ram+0x12d,3);
 t->reward=sim_reward&&(g_ram[0x10]==9||g_ram[0x10]==7)&&g_ram[0x11]==0;
 memcpy(t->rewards,g_ram+0xf360,sizeof t->rewards);
 memset(g_ram+0x1ef80,0xff,512);
 if(t->id<ZW_OUTDOOR_AREAS) {
  /* The last actor may be several areas from this pool's original home.
   * Save a canonical buffer, with staged edits, rather than that window. */
  use_area_collision(t->id);collision_window=false;
 }else if(memcmp(r->tiles,g_ram+0x2000,sizeof r->tiles)){memcpy(r->tiles,g_ram+0x2000,sizeof r->tiles);r->dirty=true;}
 if(t->id>=ZW_OUTDOOR_AREAS&&memcmp(r->ram+0x4000,g_ram+0x4000,8192))r->dirty=true;
 memcpy(t->pool?t->pool->ram:r->ram,g_ram,sizeof r->ram);
 if(t->pool)t->pool->ticks++;else r->ticks++;
 return true;
}
typedef struct WeaponTransaction {
 unsigned slot;uint8_t *actors;NativeActor result[16];NativeWeapon weapon;
 uint8_t garnish[0x800],sfx[3];bool hit;
} WeaponTransaction;
static bool weapon_transaction_scope(void*opaque) {
 WeaponTransaction*t=opaque;const uint8_t*image=other_weapon_image[t->slot];
 memcpy(g_ram,image,sizeof g_ram);
 for(unsigned k=0;k<16;k++){NativeActor actor;read_actor(&actor,t->actors,k);write_actor(g_ram,k,&actor);}
 memcpy(g_ram+0x1f800,t->actors+0x1f800,0x800);
 g_ram[0xfa0]=(uint8_t)t->slot;replaying_weapon=true;replayed_weapon_hit=false;
 if(!call(0x08833c,0x30,image[0xc4a+t->slot],t->slot,0))return false;
 t->hit=replayed_weapon_hit;
 if(t->hit) {
  for(unsigned k=0;k<16;k++)read_actor(&t->result[k],g_ram,k);
  read_weapon(&t->weapon,g_ram,t->slot);memcpy(t->garnish,g_ram+0x1f800,0x800);
  memcpy(t->sfx,g_ram+0x12d,3);
 }
 return true;
}
static void other_weapon_collisions(unsigned id,WorldActorPool*pool) {
 uint8_t*actors=pool?pool->ram:areas[id]->ram;
 for(unsigned k=0;k<10;k++)if(other_weapon_mask&(1u<<k)) {
  const uint8_t*image=other_weapon_image[k];unsigned type=image[0xc4a+k];
  bool sustained=(type==2&&image[0xc54+k])||type==44;
  if(!sustained&&(other_weapon_resolved&(1u<<k)))continue;
  int x=image[0xc04+k]|image[0xc18+k]<<8,y=image[0xbfa+k]|image[0xc0e + k]<<8;
  bool near=false;
  for(unsigned j=0;j<16;j++)if(actors[0xdd0+j]>=9) {
   int ax=actors[0xd10+j]|actors[0xd30+j]<<8,ay=actors[0xd00+j]|actors[0xd20+j]<<8;
   if(abs(ax-x)<160&&abs(ay-y)<160){near=true;break;}
  }
  if(!near)continue;
  WeaponTransaction t={0};t.slot=k;t.actors=actors;
  NativeDungeonSample saved_sample=dungeon_sample;
  bool ok=RtlGuestScopeRun(weapon_transaction_scope,&t,1000000);replaying_weapon=false;dungeon_sample=saved_sample;
  if(!ok){failures++;continue;}
  if(!t.hit)continue;
  for(unsigned j=0;j<16;j++)write_actor(actors,j,&t.result[j]);
  memcpy(actors+0x1f800,t.garnish,0x800);write_weapon(g_ram,k,&t.weapon);
  for(unsigned j=0;j<3;j++)if(t.sfx[j]!=image[0x12d+j])g_ram[0x12d+j]=t.sfx[j];
  if(!sustained)other_weapon_resolved|=(uint16_t)(1u<<k);
 }
}
static bool medallion_scope(void *opaque) {
 WeaponTransaction *t=opaque;
 memcpy(g_ram,medallion_image,sizeof g_ram);
 for(unsigned k=0;k<16;k++){NativeActor a;read_actor(&a,t->actors,k);write_actor(g_ram,k,&a);}
 memcpy(g_ram+0x1f800,t->actors+0x1f800,0x800);
 if(!call(0x06ec5c,0x30,0,medallion_slot,0))return false;
 if(medallion_image[0xc4a+medallion_slot]==28&&!call(0x0680fa,0x30,0,0,0))return false;
 for(unsigned k=0;k<16;k++)read_actor(&t->result[k],g_ram,k);
 memcpy(t->garnish,g_ram+0x1f800,0x800);memcpy(t->sfx,g_ram+0x12d,3);
 return true;
}
static void medallion_collisions(unsigned id,WorldActorPool *pool) {
 if(!medallion_pending)return;
 WeaponTransaction t={0};t.actors=pool?pool->ram:areas[id]->ram;
 if(!RtlGuestScopeRun(medallion_scope,&t,1000000)){failures++;return;}
 for(unsigned k=0;k<16;k++)write_actor(t.actors,k,&t.result[k]);
 memcpy(t.actors+0x1f800,t.garnish,0x800);
 for(unsigned k=0;k<3;k++)if(t.sfx[k]!=medallion_image[0x12d+k])g_ram[0x12d+k]=t.sfx[k];
}
static void tick_pool(unsigned id,WorldActorPool*pool) {
 if(!ensure(id))return;
 if(id<ZW_OUTDOOR_AREAS&&!prepare_actor_collision(pool?pool->ram:areas[id]->ram,id&64)){failures++;return;}
 medallion_collisions(id,pool);
 other_weapon_collisions(id,pool);
 Tick t={0};t.id=id;t.pool=pool;t.player_x=rd16(0x22);t.player_y=rd16(0x20);t.frame=g_ram[0x1a];t.player_floor=g_ram[0xee];t.freeze=g_ram[0xfc1];
 memcpy(t.player,g_ram+0x20,sizeof t.player);memcpy(t.progress,g_ram+0xf000,sizeof t.progress);
 memcpy(t.action,g_ram+0x2d0,sizeof t.action);
 t.arrows=arrow_collision_mask&~arrow_resolved_mask;
 for(unsigned k=0;k<5;k++)if(g_ram[0xc4a+k]!=9)t.arrows&=(uint16_t)~(1u<<k);
 uint8_t before[sizeof t.effect],sfx_before[3];
 for(unsigned i=0;i<sizeof combat_effects/sizeof *combat_effects;i++)before[i]=g_ram[combat_effects[i]];
 memcpy(sfx_before,g_ram+0x12d,3);
 /* The scoped machine starts with the live pending SFX, so only a native
  * attack's changed queue entry is published after restoration. */
 memcpy((pool?pool->ram:areas[id]->ram)+0x12d,sfx_before,3);
 sim_area=areas[id];sim_pool=pool;sim_reward=false;
 memset(sim_interactive,0,sizeof sim_interactive);
 sim_event_requested=false;
 NativeDungeonSample saved_sample=dungeon_sample;
 bool ok=id<ZW_OUTDOOR_AREAS?run_terrain_scope(tick_scope,&t,1000000,id&64):RtlGuestScopeRun(tick_scope,&t,1000000);
 dungeon_sample=saved_sample;
 if(t.deferred)ok=true; /* intentional deferral discarded its terrain journal */
 if(ok)for(unsigned k=0;k<16;k++)if(sim_interactive[k])(pool?pool->interactive:areas[id]->interactive)[k]=sim_interactive[k];
 if(!ok)failures++;
 else if(!t.deferred) {
  for(unsigned k=0;k<5;k++)if(t.arrow_results&(1u<<k)) {
   write_weapon(g_ram,k,&t.weapons[k]);arrow_targets[k]=t.targets[k];arrow_resolved_mask|=(uint16_t)(1u<<k);
  }
  for(unsigned i=0;i<sizeof combat_effects/sizeof *combat_effects;i++)if(t.effect[i]!=before[i])g_ram[combat_effects[i]]=t.effect[i];
  for(unsigned i=0;i<3;i++)if(t.sfx[i]!=sfx_before[i])g_ram[0x12d+i]=t.sfx[i];
  if(t.reward)for(unsigned i=0;i<sizeof t.rewards;i++)if(t.rewards[i]!=t.progress[0x360+i])g_ram[0xf360+i]=t.rewards[i];
 }
 sim_area=NULL;sim_pool=NULL;
}
static void tick_area(unsigned id,bool base) {
 if(!ensure(id))return;
 if(base)tick_pool(id,NULL);
 for(WorldActorPool*p=areas[id]->pools;p;p=p->next)tick_pool(id,p);
}
bool ZeldaWorldEnabled(void){return enabled;}
bool ZeldaWorldDrawsScene(void) {
 if(!enabled)return false;
 if(projected_dungeon())return active_world==ZW_OUTDOOR_AREAS&&last_area>=ZW_OUTDOOR_AREAS;
 return (active_world==0||active_world==64)&&(g_ram[0x10]==9||overworld_inventory()||native_dialogue()||
   native_map_transition()||outdoor_iris());
}
void ZeldaWorldEnable(void){enabled=true;}
void ZeldaWorldDisable(void){enabled=false;ZeldaWorldReset();}
void ZeldaWorldReset(void) {
 secret_context.active=false;
 puzzle_context.active=false;
 dungeon_sample.active=false;memset(dungeon_collision_rooms,0,sizeof dungeon_collision_rooms);
 live_simulated_area=-1;interaction_context_changed=false;
 medallion_pending=false;
 spawn_view=false;replaying_weapon=false;other_weapon_mask=other_weapon_resolved=0;
 for(unsigned i=0;i<ZW_AREAS;i++){if(areas[i]){free_pools(areas[i]);free(areas[i]->raster);free(areas[i]->raster_priority);free(areas[i]);areas[i]=NULL;}}
 active_world=-1;decoded=failures=0;decode_ms=0;
 collision_window=false;last_area=-1;handoffs=0;
 live_projection=live_pieces_valid=false;live_piece_count=0;
 link_projection=link_projected=false;
 weapon_piece_count=0;weapon_projection=false;
 memset(arrow_targets,0,sizeof arrow_targets);mirrored_slot=-1;
 projected_weapon=-1;projected_arrow=false;
 hud_kind=WORLD_UI_NONE;memset(hud_pixels,0,sizeof hud_pixels);
 if(g_ppu)PpuBindOverlaySurface(g_ppu,kPpuOverlaySource_Bg3,NULL,0);
}
static uint16_t *world_tile(int wx,int wy,int world) {
 if(wx<0||wx>=ZW_WORLD||wy<0||wy>=ZW_WORLD)return NULL;
 uint16_t *staged=ZeldaWorldTerrainFind(active_terrain_edits,wx,wy,(unsigned)world);
 if(staged)return staged;
 unsigned id=owner((unsigned)((wy/512)*8+wx/512+world));WorldArea*r=areas[id];
 if(!r||!r->valid)return NULL;
 unsigned x=(unsigned)(wx-(int)(id&7)*512)/16,y=(unsigned)(wy-(int)((id&63)>>3)*512)/16;
 return &r->tiles[y*64+x];
}
static void commit_collision(void) {
 if(!collision_window)return;
 for(unsigned y=0;y<collision_extent;y++)for(unsigned x=0;x<collision_extent;x++) {
  unsigned i=y*64+x;uint16_t now=rd16(0x2000+i*2);
  if(now==collision_before[i])continue;
  int wx=collision_x+(int)x*16,wy=collision_y+(int)y*16;
  uint16_t*p=world_tile(wx,wy,collision_world);
  if(p) {
   if(active_terrain_edits)ZeldaWorldTerrainStage(active_terrain_edits,wx,wy,(unsigned)collision_world,now);
   else {*p=now;areas[owner((unsigned)(wy/512*8+wx/512+collision_world))]->dirty=true;}
   collision_before[i]=now;
  }
 }
}
static bool run_terrain_scope(bool (*callback)(void *),void *context,unsigned budget,int world) {
 struct {bool window;int x,y,world;unsigned extent;uint16_t before[ZW_MAP];} saved;
 saved.window=collision_window;saved.x=collision_x;saved.y=collision_y;saved.world=collision_world;saved.extent=collision_extent;
 memcpy(saved.before,collision_before,sizeof saved.before);
 ZeldaWorldTerrainReset(&terrain_edits,(unsigned)world);active_terrain_edits=&terrain_edits;collision_window=false;
 NativeSecretContext saved_secret=secret_context;
 NativePuzzleContext saved_puzzle=puzzle_context;
 bool ok=RtlGuestScopeRun(callback,context,budget);
 secret_context=saved_secret;
 puzzle_context=saved_puzzle;
 active_terrain_edits=NULL;
 collision_window=saved.window;collision_x=saved.x;collision_y=saved.y;collision_world=saved.world;collision_extent=saved.extent;
 memcpy(collision_before,saved.before,sizeof collision_before);
 if(ok)for(unsigned n=0;n<terrain_edits.count;n++) {
  unsigned i=terrain_edits.index[n];int x=(int)(i%256)*16,y=(int)(i/256)*16;
  uint16_t *p=world_tile(x,y,world);
  if(p){*p=terrain_edits.value[i];areas[owner((unsigned)(y/512*8+x/512+world))]->dirty=true;}
 }
 return ok;
}
static bool prepare_collision(int x,int y,int world,bool decode) {
 int left=clamp((x-256)/512*512,0,3072),top=clamp((y-256)/512*512,0,3072);
 for(int row=0;row<2;row++)for(int col=0;col<2;col++) {
  unsigned id=owner((unsigned)((top/512+row)*8+left/512+col+world));
  if(decode){if(!ensure(id))return false;}
  else if(!areas[id]||!areas[id]->valid)return false;
 }
 return true;
}
static bool use_world_collision(int x,int y,int world) {
 /* Decodes are prepared at the frame boundary. No guest scope may begin
  * from inside an executing weapon's native call stack. */
 if(!prepare_collision(x,y,world,false))return false;
 int left=clamp((x-256)/512*512,0,3072),top=clamp((y-256)/512*512,0,3072);
 /* Sprite_Func5 rejects samples against separate native area bounds before
  * it even reads Map16. Those bounds must follow the collision window too. */
 wr16(0xfb8,1024);wr16(0xfba,1024);wr16(0xfbc,left);wr16(0xfbe,top);
 if(collision_window&&collision_extent==64&&collision_x==left&&collision_y==top&&collision_world==world)return true;
 commit_collision();
 collision_x=left;collision_y=top;
 collision_world=world;collision_extent=64;
 for(unsigned row=0;row<64;row++)for(unsigned col=0;col<64;col++) {
  uint16_t*p=world_tile(collision_x+(int)col*16,collision_y+(int)row*16,world);
  collision_before[row*64+col]=p?*p:0;wr16(0x2000+(row*64+col)*2,collision_before[row*64+col]);
 }
 wr16(0x708,collision_y);wr16(0x70c,collision_x>>3);wr16(0x70a,0x3f0);wr16(0x70e,0x7e);
 collision_window=true;return true;
}
static bool use_area_collision(unsigned id) {
 WorldArea*r=areas[id];if(!r||!r->valid)return false;
 commit_collision();
 collision_x=(id&7)*512;collision_y=((id&63)>>3)*512;collision_world=id&64;collision_extent=r->size/16;
 memcpy(g_ram+0x2000,r->tiles,sizeof r->tiles);memcpy(collision_before,r->tiles,sizeof collision_before);
 if(active_terrain_edits)for(unsigned y=0;y<collision_extent;y++)for(unsigned x=0;x<collision_extent;x++) {
  uint16_t *p=ZeldaWorldTerrainFind(active_terrain_edits,collision_x+(int)x*16,collision_y+(int)y*16,(unsigned)collision_world);
  if(p){collision_before[y*64+x]=*p;wr16(0x2000+(y*64+x)*2,*p);}
 }
 wr16(0x708,collision_y);wr16(0x70c,collision_x>>3);wr16(0x70a,r->size-16);wr16(0x70e,(r->size-16)>>3);
 wr16(0xfb8,r->size);wr16(0xfba,r->size);wr16(0xfbc,collision_x);wr16(0xfbe,collision_y);
 collision_window=true;return true;
}
static bool world_projectile(unsigned type) {
 return type==7||type==9||other_projectile(type);
}
static bool prepare_actor_collision(const uint8_t *ram,int world) {
 for(unsigned k=0;k<16;k++)if(ram[0xdd0+k]) {
  int x=ram[0xd10+k]|ram[0xd30+k]<<8,y=ram[0xd00+k]|ram[0xd20+k]<<8;
  if(x<ZW_WORLD&&y<ZW_WORLD&&!prepare_collision(x,y,world,true))return false;
 }
 return true;
}
static bool resident_actors_near(unsigned id,int left,int top,int right,int bottom) {
 if(!areas[id]||!areas[id]->valid)return false;
 WorldActorPool *pool=NULL;
 do {
  const uint8_t *ram=pool?pool->ram:areas[id]->ram;
  for(unsigned k=0;k<16;k++)if(ram[0xdd0+k]) {
   int x=ram[0xd10+k]|ram[0xd30+k]<<8,y=ram[0xd00+k]|ram[0xd20+k]<<8;
   if(x>=left&&x<right&&y>=top&&y<bottom)return true;
  }
  pool=pool?pool->next:areas[id]->pools;
 }while(pool);
 return false;
}
static bool projectile_near_area(unsigned id) {
 int ax=area_x(id),ay=area_y(id),size=(int)area_size(id);
 for(unsigned k=0;k<10;k++)if(world_projectile(g_ram[0xc4a+k])) {
  int x=g_ram[0xc04+k]|g_ram[0xc18+k]<<8,y=g_ram[0xbfa+k]|g_ram[0xc0e + k]<<8;
  if(x+64>=ax&&x-64<ax+size&&y+64>=ay&&y-64<ay+size)return true;
 }
 return false;
}
bool ZeldaWorldFrameBegin(uint32_t *inputs) {
 replay_boundary(inputs);
 link_projected=false;
 live_simulated_area=-1;interaction_context_changed=false;
 bomb_damage_mask=0;
 medallion_pending=false;
 arrow_collision_mask=arrow_resolved_mask=0;
 other_weapon_mask=other_weapon_resolved=0;
 for(unsigned k=0;k<5;k++)if(g_ram[0xc4a+k]!=10)memset(&arrow_targets[k],0,sizeof arrow_targets[k]);
 collision_window=false;
 if(projected_dungeon()){
  collision_window=false;
  if(dungeon_playable()) {
   uint16_t rooms[ZD_ROOM_COUNT];unsigned n=dungeon_component(rd16(0xa0),rooms);
   memset(dungeon_collision_rooms,0,sizeof dungeon_collision_rooms);
   for(unsigned i=0;i<n;i++)if(ensure(ZW_OUTDOOR_AREAS+rooms[i]))dungeon_collision_rooms[rooms[i]]=true;
  }
  return true;
 }
 if((overworld_inventory()||native_dialogue()||native_map_fade())&&active_world>=0) {
  /* The native menu still draws sprites, but pauses their gameplay through
   * its own submodule checks. Retain world projection for that draw pass. */
  use_area_collision(owner(rd16(0x8a)));return true;
 }
 /* Mode 7 temporarily replaces native terrain graphics. Retain the last
  * world's projected actors until the original map loader restores it. */
 if(active_world>=0&&(native_world_map()||native_map_transition()))return true;
 if(!playable()||active_world<0){live_pieces_valid=false;live_piece_count=0;return true;}
 restore_geographic_context();
 wr16(0x22,ZeldaWorldLinkCoordinate(rd16(0x22)));wr16(0x20,ZeldaWorldLinkCoordinate(rd16(0x20)));
 if(!prepare_collision(rd16(0x22),rd16(0x20),active_world,true))return true;
 if(!prepare_actor_collision(g_ram,active_world))return true;
 for(unsigned k=0;k<10;k++)if(world_projectile(g_ram[0xc4a+k])) {
  int x=g_ram[0xc04+k]|g_ram[0xc18+k]<<8,y=g_ram[0xbfa+k]|g_ram[0xc0e + k]<<8;
  if(x<ZW_WORLD&&y<ZW_WORLD&&!prepare_collision(x,y,active_world,true))return true;
 }
 use_world_collision(rd16(0x22),rd16(0x20),active_world);
 return true;
}
static bool adopt_area(unsigned id,bool crossing) {
 WorldArea*r=areas[id];if(!r||!r->valid)return false;
 /* Weather stays live when the party crosses a cached outdoor area. Carry
  * the same overlay map and phase that the world compositor is displaying. */
 const WorldArea*background=background_math_area(r);
 NativeActor travelers[16];uint8_t source[16],destination[16];unsigned count=0;
 bool occupied[16],reserved[16]={false};for(unsigned k=0;k<16;k++)occupied[k]=r->ram[0xdd0+k]!=0;
 unsigned previous=native_area();
 for(int k=15;k>=0;k--)if(traveling_actor(g_ram,(unsigned)k)) {
  int dest=-1;
  if(!occupied[k])dest=k;
  else for(int j=15;j>=0;j--)if(!occupied[j]){dest=j;break;}
  /* Match the original dynamic allocator's expendable guard-probe policy.
   * Preflight every traveler before changing either live pool. */
  if(dest<0)for(int j=15;j>=0;j--)if(!reserved[j]&&r->ram[0xe20+j]==0x41&&r->ram[0xdb0+j]){dest=j;break;}
  if(dest<0)return false;
  read_actor(&travelers[count],g_ram,(unsigned)k);source[count]=(uint8_t)k;
  destination[count++]=(uint8_t)dest;occupied[dest]=reserved[dest]=true;
 }
 /* Only area-owned state crosses this handoff. Player action/stack, all
  * native progress/SRAM, input, audio, clocks and portal history stay live. */
 /* $0BF0..$0C99 is the player's global ancilla pool. Copying the whole
  * sprite slab silently replaced a traveling arrow/bomb with stale data. */
 copy_actor_context(g_ram,r->ram);
 memcpy(g_ram+0x2000,r->tiles,sizeof r->tiles);
 memcpy(g_ram+0x4000,r->ram+0x4000,0x8000);
 memcpy(g_ram+0x1d000,r->ram+0x1d000,0x3000);
 for(unsigned i=0;i<count;i++) {
  write_actor(g_ram,destination[i],&travelers[i]);
  for(unsigned k=0;k<5;k++)if(arrow_targets[k].valid&&arrow_targets[k].area==previous&&
      !arrow_targets[k].pool&&arrow_targets[k].slot==source[i]) {
   arrow_targets[k].area=(uint16_t)id;arrow_targets[k].slot=destination[i];
  }
 }
 memcpy(g_ram+0xaa0,r->ram+0xaa0,9);
 memcpy(g_ram+0xc2f8,r->ram+0xc2f8,8);
 memcpy(g_ram+0x600,r->ram+0x600,0x18);
 memcpy(g_ram+0x708,r->ram+0x708,0x18);
 wr16(0x8a,id);wr16(0x40a,id);
 wr16(0x700,((rd16(0x20)&0x1e00)>>5)|((rd16(0x22)&0x1e00)>>8));
 wr16(0x410,0);wr16(0x416,0);g_ram[0x11]=g_ram[0xb0]=g_ram[0x126]=0;
 g_ram[0x95]=g_ram[0xc011]=g_ram[0xc00b]=0;
 int ax=(id&7)*512,ay=((id&63)>>3)*512;
 int sx=clamp((int)rd16(0x22)-128,ax,ax+(int)r->size-256);
 int sy=clamp((int)rd16(0x20)-112,ay,ay+(int)r->size-224);
 wr16(0xe0,sx);wr16(0xe2,sx);wr16(0xe6,sy);wr16(0xe8,sy);
 wr16(0x618,sy+114);wr16(0x61a,sy+112);wr16(0x61c,sx+130);wr16(0x61e,sx+128);
 memset(g_ram+0x624,0,8);
 memcpy(g_ppu->vram+0x2000,r->vram+0x2000,0x4000);
 memcpy(g_ppu->vram+0x1000,background->vram+0x1000,0x2000);
 memcpy(g_ppu->vram+0x5000,r->vram+0x5000,0x2000);
 g_ram[0x1c]=background->background.main;g_ram[0x1d]=background->background.sub;
 g_ram[0x99]=background->background.select;g_ram[0x9a]=background->background.math;
 memcpy(g_ram+0x9c,background->ram+0x9c,3);
 wr16(0xe0,sx+background->background.scroll[0]-background->background.scroll[1]);
 wr16(0xe6,sy+background->background.scroll[2]-background->background.scroll[3]);
 g_ppu->cgram[0]=r->palette[0];wr16(0xc300,r->palette[0]);wr16(0xc500,r->palette[0]);
 for(unsigned i=32;i<240;i++) {
  if(i>=0xd0&&i<0xe0)continue;
  g_ppu->cgram[i]=r->palette[i];wr16(0xc300+i*2,r->palette[i]);wr16(0xc500+i*2,r->palette[i]);
 }
 g_ram[0x15]=1;
 if(crossing)handoffs++;return true;
}
/* Page whole native pools, preserving slot-relative parent/probe links. The
 * physical pool identity follows its RAM, OAM, clocks and interaction tags;
 * attached arrows are remapped at this one frame boundary. */
static void swap_pool_contents(WorldArea *r,WorldActorPool *p) {
 static WorldActorPool scratch;
 memcpy(scratch.ram,r->ram,sizeof r->ram);memcpy(r->ram,p->ram,sizeof r->ram);memcpy(p->ram,scratch.ram,sizeof r->ram);
 memcpy(scratch.pieces,r->pieces,sizeof r->pieces);memcpy(r->pieces,p->pieces,sizeof r->pieces);memcpy(p->pieces,scratch.pieces,sizeof r->pieces);
 memcpy(scratch.interactive,r->interactive,sizeof r->interactive);memcpy(r->interactive,p->interactive,sizeof r->interactive);memcpy(p->interactive,scratch.interactive,sizeof r->interactive);
 uint64_t ticks=r->ticks;r->ticks=p->ticks;p->ticks=ticks;
 unsigned pieces=r->piece_count;r->piece_count=p->piece_count;p->piece_count=pieces;
}
static void remap_paged_arrows(unsigned id,unsigned page) {
 for(unsigned k=0;k<5;k++) {
  ArrowTarget *t=&arrow_targets[k];if(!t->valid||t->area!=id)continue;
  /* Portals/held actors belong to the live machine, not the cached pool. */
  if(!t->pool&&owner(rd16(0x8a))==id&&traveling_actor(g_ram,t->slot))continue;
  if(!t->pool)t->pool=(uint8_t)page;else if(t->pool==page)t->pool=0;
 }
}
static void restore_geographic_context(void) {
 if(!playable()||active_world<0||active_world>=ZW_OUTDOOR_AREAS)return;
 unsigned current=owner(rd16(0x8a)),geographic=owner(ZeldaWorldCell(rd16(0x22)+8,rd16(0x20)+16,(unsigned)active_world));
 if(current==geographic||!areas[current]||!areas[current]->valid)return;
 if(!ensure(geographic)){failures++;return;}
 commit_collision();capture(current);collision_window=false;
 if(adopt_area(geographic,false))last_area=(int)geographic;else failures++;
}
static void select_interaction_context(void) {
 if(active_world<0||active_world>=ZW_OUTDOOR_AREAS)return;
 /* Native spell flashes own the live palette until their restore phase. */
 if(g_ram[0x5d]>=8&&g_ram[0x5d]<=10)return;
 unsigned current=owner(rd16(0x8a)),selected=current,page=0;WorldActorPool *selected_pool=NULL;
 int best=96*96,px=rd16(0x22),py=rd16(0x20)+8;
 for(unsigned id=(unsigned)active_world;id<(unsigned)active_world+64;id++) {
  WorldArea *r=areas[id];if(!r||!r->valid||owner(id)!=id)continue;
  WorldActorPool *pool=NULL;unsigned n=0;
  do {
   const uint8_t *ram=pool?pool->ram:id==current?g_ram:r->ram;
   const uint16_t *tags=pool?pool->interactive:r->interactive;
   for(unsigned k=0;k<16;k++)if(ram[0xdd0+k]>=9&&tags[k]==(uint16_t)ram[0xe20+k]+1) {
    int x=ram[0xd10+k]|ram[0xd30+k]<<8,y=ram[0xd00+k]|ram[0xd20+k]<<8;
    int dx=x-px,dy=y-py;if(abs(dx)>=96||abs(dy)>=96)continue;
    int d=dx*dx+dy*dy;
    if(d<best){best=d;selected=id;selected_pool=pool;page=n;}
   }
   pool=pool?pool->next:r->pools;n++;
  }while(pool);
 }
 if(selected==current&&!selected_pool)return;
 if(!areas[current]||!areas[current]->valid)return;
 commit_collision();capture(current);collision_window=false;
 if(selected_pool){swap_pool_contents(areas[selected],selected_pool);remap_paged_arrows(selected,page);}
 if(!adopt_area(selected,false)) {
  if(selected_pool){remap_paged_arrows(selected,page);swap_pool_contents(areas[selected],selected_pool);}
  failures++;return;
 }
 last_area=(int)selected;interaction_context_changed=true;
}
/* The part of the floor a zoomed-out view shows: what the game's own camera
 * can reach now. Follows the guest frame by frame, but is presentation only. */
static struct {
 bool valid;
 unsigned room;
 uint64_t generation;
 ZeldaSpan x,y;          /* limits before the current scroll between quadrants or rooms */
 ZeldaIndoorArea shown;
} indoor;
static bool indoor_scroll(void) {return g_ram[0x10]==7&&(g_ram[0x11]==1||g_ram[0x11]==2);}
static void indoor_follow(void) {
 enum { STEP=8 };        /* a wall blown open joins two parts: widen, do not jump */
 const unsigned room=rd16(0xa0);
 const bool known=indoor.valid&&indoor.generation==RtlStateGeneration();
 if(indoor_scroll()) {
  const int x=(int16_t)rd16(0xe2),y=(int16_t)rd16(0xe8);
  if(known) {
   int full_x,full_y;ZeldaEnteredRoomSize(&full_x,&full_y);
   indoor.shown=ZeldaIndoorBetween(indoor.x,indoor.y,ZeldaRoomSpan(kZeldaRoomLimitsX,full_x),
     ZeldaRoomSpan(kZeldaRoomLimitsY,full_y),x,y);
   indoor.room=room;
  }else indoor.shown=ZeldaIndoorReach((ZeldaSpan){x,x},(ZeldaSpan){y,y});
  return;
 }
 /* Falls, stairs and warps load the next room out of sight. Keep the last
  * one until its picture is there too. */
 if(known&&last_area!=(int)(ZW_OUTDOOR_AREAS+room))return;
 indoor.x=ZeldaRoomSpan(kZeldaRoomLimitsX,g_ram[0xa6]);
 indoor.y=ZeldaRoomSpan(kZeldaRoomLimitsY,g_ram[0xa7]);
 const ZeldaIndoorArea reach=ZeldaIndoorReach(indoor.x,indoor.y);
 indoor.shown=known&&indoor.room==room?ZeldaIndoorToward(indoor.shown,reach,STEP):reach;
 indoor.room=room;indoor.generation=RtlStateGeneration();indoor.valid=true;
}
static void dungeon_step(void);
static void dungeon_frame_end(void) {dungeon_step();indoor_follow();service_commands();}
static void dungeon_step(void) {
 if(!dungeon_playable()) {
  /* Pressure plates, doors and entrance fades keep the expanded bounds.
   * A pending destination must not capture the previous room's tile buffer. */
  if(g_ram[0x10]==7&&rd16(0xa0)<ZD_ROOM_COUNT&&rd16(0xa0)==rd16(0x48e)) {
   unsigned id=ZW_OUTDOOR_AREAS+rd16(0xa0);
   if(g_ram[0x11]==15&&active_world!=ZW_OUTDOOR_AREAS) {
    if(!areas[id])areas[id]=calloc(1,sizeof(WorldArea));
    if(areas[id]){areas[id]->size=512;active_world=ZW_OUTDOOR_AREAS;last_area=(int)id;}
   }
   if(last_area==(int)id&&areas[id]){collision_window=false;capture(id);areas[id]->populated=true;}
  }
  return;
 }
 unsigned id=ZW_OUTDOOR_AREAS+rd16(0xa0);
 if(active_world!=ZW_OUTDOOR_AREAS){last_area=-1;live_pieces_valid=false;}
 if(!areas[id])areas[id]=calloc(1,sizeof(WorldArea));
 WorldArea*r=areas[id];if(!r)return;r->size=512;
 if(last_area>=ZW_OUTDOOR_AREAS&&id!=(unsigned)last_area&&dungeon_restore_actors(id))handoffs++;
 collision_window=false;capture(id);r->populated=true;
 active_world=ZW_OUTDOOR_AREAS;last_area=(int)id;
 native_oam_x=rd16(0xe2);native_oam_y=rd16(0xe8);
 uint16_t rooms[ZD_ROOM_COUNT];unsigned n=dungeon_component(id-ZW_OUTDOOR_AREAS,rooms);
 /* Zoomed out shows no further rooms, so it wakes none either. */
 int scale=zoom<ZW_ZOOM_NORMAL?ZW_ZOOM_NORMAL:zoom;
 int w=clamp(drawable_w/scale,128,8192),h=clamp(drawable_h/scale,96,10240);
 int x=rd16(0x22),y=ZeldaWorldFollowY(rd16(0x20),rd16(0x24),g_ram[0x78]);
 uint64_t before=SDL_GetPerformanceCounter();
 for(unsigned i=0;i<n;i++) {
  unsigned next=ZW_OUTDOOR_AREAS+rooms[i];int ax=area_x(next),ay=area_y(next);
  if(next!=id&&(atlas||projectile_near_area(next)||(ax<x+w/2+512&&ax+512>x-w/2-512&&ay<y+h/2+512&&ay+512>y-h/2-512)))tick_area(next,true);
 }
 simulation_ms=(SDL_GetPerformanceCounter()-before)*1000.0/SDL_GetPerformanceFrequency();
}
void ZeldaWorldFrameEnd(void) {
 ZeldaWorldSpawnEnd();
 ZeldaWorldSpritesEnd();
 if(held_transition_velocity){g_ram[0x30]=held_vy;g_ram[0x31]=held_vx;held_transition_velocity=false;}
 /* Module09 draws Link AFTER Sprite_Main, using the restored native camera.
  * The native OAM prefix contains global actors/weapons plus that final Link
  * draw; the per-area lists contain the independently projected enemies. */
 if(!link_projected&&projected_scene()&&live_pieces_valid&&native_area()<ZW_AREAS&&areas[native_area()]) {
  live_piece_count=0;
  collect_oam(areas[native_area()],live_pieces,&live_piece_count,rd16(0xe2),rd16(0xe8));
 }
 if(projected_dungeon()){dungeon_frame_end();return;}
 if(playable())for(unsigned k=0;k<10;k++) {
  unsigned type=g_ram[0xc4a+k];
  if(world_projectile(type)&&
    ((g_ram[0xc04+k]|g_ram[0xc18+k]<<8)>=ZW_WORLD||(g_ram[0xbfa+k]|g_ram[0xc0e + k]<<8)>=ZW_WORLD))g_ram[0xc4a+k]=0;
 }
 /* Native travel owns its destination and may have already repurposed the
  * tile buffer. Only an uninterrupted overworld frame can commit our window
  * or choose a geographic handoff. Menus/travel resume through capture. */
 bool continuous=playable()&&last_area>=0&&owner(rd16(0x8a))==(unsigned)last_area&&
   (rd16(0x8a)&64)==active_world;
 if(continuous)commit_collision();
 native_oam_x=rd16(0xe2);native_oam_y=rd16(0xe8);
 if(continuous) {
  int px=ZeldaWorldLinkCoordinate(rd16(0x22)),py=ZeldaWorldLinkCoordinate(rd16(0x20));
  wr16(0x22,px);wr16(0x20,py);
  unsigned geographic=owner(ZeldaWorldCell(px+8,py+16,(unsigned)active_world));
  if(geographic!=(unsigned)last_area) {
   if(areas[last_area])capture((unsigned)last_area);
   collision_window=false;
   if(!adopt_area(geographic,true))failures++;
  }
 }
 if(!playable()){
  /* A native puzzle cutscene consumes canonical tile addresses on its next
   * frame. Finish this frame's stitched edits before handing it that buffer. */
  if(collision_window&&g_ram[0x10]==9&&last_area>=0&&owner(rd16(0x8a))==(unsigned)last_area)
   use_area_collision((unsigned)last_area);
  collision_window=false;last_area=-1;
  /* The native loader has finished before the outdoor iris opens. Publish
   * that exterior now, rather than showing a 256px view until player control
   * resumes. Closing/opening still use the original modules and timing. */
  if((outdoor_iris()||outdoor_walk())&&(g_ram[0x94]&7)==1&&!(g_ram[0x13]&0x80)) {
   unsigned id=owner(rd16(0x8a));active_world=id&64;
   if(!areas[id]){areas[id]=calloc(1,sizeof(WorldArea));if(areas[id])areas[id]->size=area_size(id);}
   if(areas[id])capture(id);
  }
  service_commands();return;
 }
 unsigned id=owner(rd16(0x8a));active_world=id&64;
 if(!areas[id]){areas[id]=calloc(1,sizeof(WorldArea));if(!areas[id])return;areas[id]->size=area_size(id);}
 if(!continuous)collision_window=false;
 if(areas[id]->populated)memset(g_ram+0x1ef80,0xff,512);
 capture(id);
 if(!areas[id]->populated) {
  PoolReserve reserve;Decode d={id,areas[id],&reserve};free_pools(areas[id]);
  bool ok=prepare_reserve(&reserve);
  if(ok)ok=RtlGuestScopeRun(populate_scope,&d,2000000);
  release_reserve(&reserve);
  if(ok) {
   /* Publish the populated base pool while preserving global ancillas. */
   copy_actor_context(g_ram,areas[id]->ram);
   memcpy(g_ram+0x1d000,areas[id]->ram+0x1d000,0x3000);
   remove_cached_travelers(areas[id]->ram);
  }else {free_pools(areas[id]);areas[id]->populated=false;failures++;}
 }
 collision_window=false;last_area=(int)id;
 uint64_t before=SDL_GetPerformanceCounter();
 int w=clamp(drawable_w/zoom,128,ZW_WORLD),h=clamp(drawable_h/zoom,96,ZW_WORLD);
 int x=(int)rd16(0x22),y=ZeldaWorldFollowY(rd16(0x20),rd16(0x24),g_ram[0x78]);
 for(unsigned next=(unsigned)active_world;next<(unsigned)active_world+64;next++) {
  if(owner(next)!=next)continue;
  int ax=(next&7)*512,ay=((next&63)>>3)*512,size=(int)area_size(next);
  if(atlas||projectile_near_area(next)||resident_actors_near(next,x-w/2-512,y-h/2-512,x+w/2+512,y+h/2+512)||
    (ax<x+w/2+512&&ax+size>x-w/2-512&&ay<y+h/2+512&&ay+size>y-h/2-512))tick_area(next,next!=(unsigned)(live_simulated_area>=0?live_simulated_area:(int)id));
 }
 simulation_ms=(SDL_GetPerformanceCounter()-before)*1000.0/SDL_GetPerformanceFrequency();
 service_commands();
}
bool ZeldaWorldEvent(const SDL_Event *event) {
 if(!enabled)return false;
#ifndef RECOMP_LAUNCHER_HAS_CAMERA_ZOOM
 if(event->type==SDL_MOUSEWHEEL&&event->wheel.y!=0&&!(SDL_GetModState()&KMOD_CTRL)) {
  zoom=clamp(zoom+(event->wheel.y<0?1:-1),1,8);return true;
 }
#endif
 if((event->type==SDL_KEYDOWN||event->type==SDL_KEYUP)&&SNESRECOMP_SDL_EVENT_KEY(*event)==SDLK_F4&&
   !(SNESRECOMP_SDL_EVENT_MOD(*event)&(KMOD_CTRL|KMOD_SHIFT|KMOD_ALT|KMOD_GUI))) {
  if(event->type==SDL_KEYDOWN&&!event->key.repeat)atlas=!atlas;
  return true; /* F4 must not also load the stock fourth savestate slot. */
 }
 return false;
}
static void draw_piece(const WorldArea*r,const WorldPiece*p,int w,int h) {
 unsigned base=(r->obsel&7)<<13;
 if(p->flags&1)base+=((r->obsel&0x18)+8)<<9;
 for(unsigned y=0;y<p->size;y++)for(unsigned x=0;x<p->size;x++) {
  int ox=p->x+(int)x-camera_x,oy=p->y+(int)y-camera_y;
  if(ox<0||ox>=w||oy<0||oy>=h)continue;
  if(((p->flags>>4)&3)<canvas_priority[(size_t)oy*w+ox])continue;
  unsigned u=(p->flags&64)?p->size-1-x:x,v=(p->flags&128)?p->size-1-y:y;
  unsigned tile=(((p->tile>>4)+(v>>3))<<4)|(((p->tile&15)+(u>>3))&15);
  unsigned adr=(base+tile*16+(v&7))&0x7fff,s=7-(u&7),a=r->vram[adr],b=r->vram[(adr+8)&0x7fff];
  unsigned pixel=((a>>s)&1)|(((a>>(s+8))&1)<<1)|(((b>>s)&1)<<2)|(((b>>(s+8))&1)<<3);
  if(pixel) {
   uint32_t rgb=color(r->palette[128+((p->flags>>1)&7)*16+pixel]);
   canvas[(size_t)oy*w+ox]=((p->flags>>1)&7)>=4?background_math(r,rgb,4,p->x+x,p->y+y):rgb;
  }
 }
}
void ZeldaWorldPrepareNativeHud(void) {
 /* Capture BG3 during the one normal native scanout. Transparent pixels
  * stay transparent; no terrain, OBJ, IRQ or simulation is replayed here. */
 hud_kind=!enabled?WORLD_UI_NONE:native_dialogue()?WORLD_UI_DIALOGUE:
   (g_ram[0x10]==9||native_map_fade()||outdoor_iris()||(projected_dungeon()&&!dungeon_inventory()))?WORLD_UI_HUD:
   (overworld_inventory()||dungeon_inventory())?WORLD_UI_INVENTORY:WORLD_UI_NONE;
 PpuBindOverlaySurface(g_ppu,kPpuOverlaySource_Bg3,hud_kind?(uint8_t*)hud_pixels:NULL,256*4);
 if(hud_kind)PpuSetOverlayCapture(g_ppu,kPpuOverlaySource_Bg3,0,0,256,
   (hud_kind==WORLD_UI_INVENTORY||hud_kind==WORLD_UI_DIALOGUE)?224:ZW_HUD,0);
}
static void draw_hud(int w,int h,int dw,int dh) {
 if(!hud_kind||dw<=0||dh<=0)return;
 /* Map the actual fitted viewport into canvas pixels. HUD scale depends on
  * the window, not world zoom or atlas dimensions. The native three groups
  * retain their own padding: magic/item left, counters center, LIFE right. */
 SnesDisplayViewport viewport=SnesDisplayAspect_FitViewport((double)w/h,dw,dh);
 int vw=viewport.width,vh=viewport.height;if(vw<1||vh<1)return;
 if(hud_kind==WORLD_UI_INVENTORY||hud_kind==WORLD_UI_DIALOGUE) {
  /* The inventory is native BG3. Keep the world and its expanded bounds
   * behind its transparent pixels instead of displaying a stale BG1/2
   * tilemap left over from an earlier native screen. */
  int scale=clamp(vw/256<vh/224?vw/256:vh/224,1,4);
  int px=(vw-256*scale)/2,py=(vh-224*scale)/2;
  unsigned box=rd16(0x1cd2)&1023;
  int bx=(int)(box&31)*8,by=(int)(box>>5)*8;
  int rows=g_ram[0x1cd4]==1?clamp(g_ram[0x1cd7],0,8):g_ram[0x1cd4]>=2?8:0;
  for(int y=0;y<h;y++) {
   int vy=(int)((int64_t)(2*y+1)*vh/(2*h))-py;
   if(vy<0||vy>=224*scale)continue;
   if(hud_kind==WORLD_UI_DIALOGUE&&vy<ZW_HUD*scale)continue;
   for(int x=0;x<w;x++) {
    int vx=(int)((int64_t)(2*x+1)*vw/(2*w))-px;
    if(vx<0||vx>=256*scale)continue;
    /* The native text box's black window is separate from transparent BG3.
     * Its original tile origin and incremental border rows define the mask. */
    if(hud_kind==WORLD_UI_DIALOGUE&&vx/scale>=bx&&vx/scale<bx+192&&
       vy/scale>=by&&vy/scale<by+rows*8)canvas[(size_t)y*w+x]=0xff000000u;
    uint32_t p=hud_pixels[(vy/scale)*256+vx/scale];
    if(p>>24)canvas[(size_t)y*w+x]=p;
   }
  }
  if(hud_kind==WORLD_UI_INVENTORY)return;
 }
 int scale=clamp(vh/360,1,4);if(scale>vw/256)scale=vw/256;if(scale<1)scale=1;
 static const unsigned starts[]={0,64,160},ends[]={64,160,256};
 for(unsigned band=0;band<3;band++) {
  int bw=(int)(ends[band]-starts[band])*scale;
  int px=band==0?0:band==1?(vw-bw)/2:vw-bw;
  int left=clamp((int)((int64_t)px*w/vw),0,w),right=clamp((int)(((int64_t)(px+bw)*w+vw-1)/vw),0,w);
  int bottom=clamp((int)(((int64_t)ZW_HUD*scale*h+vh-1)/vh),0,h);
  for(int y=0;y<bottom;y++) {
   int sy=(int)(((int64_t)(2*y+1)*vh)/(2*h))/scale;if(sy>=ZW_HUD)continue;
   for(int x=left;x<right;x++) {
    int sx=((int)(((int64_t)(2*x+1)*vw)/(2*w))-px)/scale;
    if(sx<0||sx>=(int)(ends[band]-starts[band]))continue;
    uint32_t p=hud_pixels[sy*256+starts[band]+(unsigned)sx];
    if(p>>24)canvas[(size_t)y*w+x]=p;
   }
  }
 }
}
static void animate_area(WorldArea*r) {
 /* Share the native animation clock, retaining each area's own decoded
  * pack. Neighbor simulation does not run NMI, so its cached VRAM otherwise
  * remains frozen on the first frame. Never advance a clock in presentation. */
 unsigned source=rd16(0xadc);
 if(source!=0xa680&&source!=0xaa80&&source!=0xae80)return;
 unsigned destination=r->ram[0x1b]?0x3b00:0x3c00;
 if(memcmp(r->vram+destination,r->ram+source,0x400)) {
  stale_tiles(r,(destination-ZW_TILES)/16,32,r->ram+source);
  memcpy(r->vram+destination,r->ram+source,0x400);
 }
}
static const uint32_t*dungeon_present(int dw,int dh,int*width,int*height) {
 if(active_world!=ZW_OUTDOOR_AREAS||last_area<ZW_OUTDOOR_AREAS||!projected_dungeon())return NULL;
 uint16_t rooms[ZD_ROOM_COUNT];unsigned n=dungeon_component((unsigned)last_area-ZW_OUTDOOR_AREAS,rooms);
 if(!n)return NULL;
 const bool bounded=!atlas&&zoom<ZW_ZOOM_NORMAL;
 if(bounded&&indoor_scroll()) {
  /* A one-way door does not join the two rooms of a scroll in the graph. */
  unsigned i=0;while(i<n&&rooms[i]!=rd16(0xa0))i++;
  if(i==n&&n<ZD_ROOM_COUNT&&rd16(0xa0)<ZD_ROOM_COUNT)rooms[n++]=rd16(0xa0);
 }
 int left=8192,top=10240,right=0,bottom=0;
 for(unsigned i=0;i<n;i++) {
  unsigned id=ZW_OUTDOOR_AREAS+rooms[i];int x=area_x(id),y=area_y(id);
  if(x<left)left=x;if(y<top)top=y;if(x+512>right)right=x+512;if(y+512>bottom)bottom=y+512;
 }
 drawable_w=dw;drawable_h=dh;
 int w=atlas?right-left:clamp(dw/zoom,128,right-left);
 int h=atlas?bottom-top:clamp(dh/zoom,96,bottom-top);
 int view_x=clamp((int)rd16(0x22)-w/2,left,right-w);
 int view_y=clamp(ZeldaWorldFollowY(rd16(0x20),rd16(0x24),g_ram[0x78])-h/2,top,bottom-h);
 if(atlas){view_x=left;view_y=top;}
 if(bounded) {
  if(!indoor.valid||indoor.generation!=RtlStateGeneration())indoor_follow();
  const ZeldaIndoorArea a=indoor.shown;
  const ZeldaIndoorView v=ZeldaIndoorViewFor(a,dw,dh,zoom,ZW_ZOOM_NORMAL,
    rd16(0x22),ZeldaWorldFollowY(rd16(0x20),rd16(0x24),g_ram[0x78]));
  w=v.width;h=v.height;view_x=v.x;view_y=v.y;
  left=a.left;top=a.top;right=a.right;bottom=a.bottom;
 }
 size_t count=(size_t)w*h;
 if(count>canvas_capacity) {
  uint32_t*p=realloc(canvas,count*4);if(!p)return NULL;canvas=p;
  uint8_t*q=realloc(canvas_priority,count);if(!q)return NULL;canvas_priority=q;canvas_capacity=count;
 }
 uint64_t before=SDL_GetPerformanceCounter();
 camera_x=view_x;camera_y=view_y;
 /* The part of the canvas inside the bounds; all of it unless zoomed out. */
 const int in_l=clamp(left-camera_x,0,w),in_r=clamp(right-camera_x,0,w);
 const int in_t=clamp(top-camera_y,0,h),in_b=clamp(bottom-camera_y,0,h);
 for(size_t i=0;i<count;i++)canvas[i]=0xff000000u;
 memset(canvas_priority,0,count);
 for(unsigned i=0;i<n;i++) {
  unsigned id=ZW_OUTDOOR_AREAS+rooms[i];int ax=area_x(id),ay=area_y(id);
  ay-=quake_background_y();
  int l=clamp(ax-camera_x,in_l,in_r),t=clamp(ay-camera_y,in_t,in_b),r=clamp(ax+512-camera_x,in_l,in_r),b=clamp(ay+512-camera_y,in_t,in_b);
  if(l>=r||t>=b||!ensure(id))continue;
  WorldArea*area=areas[id];animate_area(area);rasterize(id);if(!area->raster||!area->raster_priority)continue;
  for(int y=t;y<b;y++) {
   size_t src=(size_t)(y+camera_y-ay)*512+l+camera_x-ax,dst=(size_t)y*w+l;
   memcpy(canvas+dst,area->raster+src,(size_t)(r-l)*4);memcpy(canvas_priority+dst,area->raster_priority+src,(size_t)(r-l));
  }
 }
 unsigned active=native_area();
 for(unsigned i=0;i<n;i++) {
  unsigned id=ZW_OUTDOOR_AREAS+rooms[i];WorldArea*r=areas[id];if(!r||!r->valid)continue;
  if(bounded&&(area_x(id)>=right||area_x(id)+512<=left||area_y(id)>=bottom||area_y(id)+512<=top))continue;
  if(id!=active||live_pieces_valid)for(unsigned j=r->piece_count;j--;)draw_piece(r,&r->pieces[j],w,h);
 }
 WorldArea*r=active<ZW_AREAS?areas[active]:NULL;
 if(r&&live_pieces_valid) {
  for(unsigned i=weapon_piece_count;i--;)draw_piece(r,&weapon_pieces[i],w,h);
  for(unsigned i=live_piece_count;i--;)draw_piece(r,&live_pieces[i],w,h);
 }else if(r) {
  WorldPiece pieces[128];unsigned c=0;collect_oam(r,pieces,&c,native_oam_x,native_oam_y);
  for(unsigned i=c;i--;)draw_piece(r,&pieces[i],w,h);
 }
 if(bounded)for(int y=0;y<h;y++) {
  /* Actors may stand partly outside what is shown. */
  uint32_t*row=canvas+(size_t)y*w;const int l=y<in_t||y>=in_b?w:in_l;
  for(int x=0;x<l;x++)row[x]=0xff000000u;
  for(int x=l==w?w:in_r;x<w;x++)row[x]=0xff000000u;
 }
 draw_hud(w,h,dw,dh);picture_width=w;picture_height=h;*width=w;*height=h;
 render_ms=(SDL_GetPerformanceCounter()-before)*1000.0/SDL_GetPerformanceFrequency();return canvas;
}
const uint32_t *ZeldaWorldPresent(const uint32_t *native,int native_pitch,
    int dw,int dh,int *width,int *height) {
#ifdef RECOMP_LAUNCHER_HAS_CAMERA_ZOOM
 zoom=recomp_camera_update(enabled&&!atlas&&projected_scene()&&
     (g_ram[0x10]==7||g_ram[0x10]==9)&&!native_dialogue()&&!native_map_transition(),ZW_ZOOM_NORMAL);
#endif
 if(!ZeldaWorldDrawsScene())return NULL;
 if(projected_dungeon())return dungeon_present(dw,dh,width,height);
 drawable_w=dw;drawable_h=dh;
 int w=atlas?ZW_WORLD:clamp(dw/zoom,128,ZW_WORLD),h=atlas?ZW_WORLD:clamp(dh/zoom,96,ZW_WORLD);
 size_t count=(size_t)w*h;
 if(count>canvas_capacity){
  uint32_t*p=realloc(canvas,count*4);if(!p)return NULL;canvas=p;
  uint8_t*q=realloc(canvas_priority,count);if(!q)return NULL;canvas_priority=q;canvas_capacity=count;
 }
 uint64_t before=SDL_GetPerformanceCounter();
 camera_x=atlas?0:clamp((int)rd16(0x22)-w/2,0,ZW_WORLD-w);
 camera_y=atlas?0:clamp(ZeldaWorldFollowY(rd16(0x20),rd16(0x24),g_ram[0x78])-h/2,0,ZW_WORLD-h);
 memset(canvas,0,count*4);
 memset(canvas_priority,0,count);
 for(unsigned id=(unsigned)active_world;id<(unsigned)active_world+64;id++) {
  if(owner(id)!=id)continue;
  int ax=(id&7)*512,ay=((id&63)>>3)*512,size=(int)area_size(id);
  ay-=quake_background_y();
  int l=clamp(ax-camera_x,0,w),t=clamp(ay-camera_y,0,h);
  int rr=clamp(ax+size-camera_x,0,w),bb=clamp(ay+size-camera_y,0,h);
  if(l>=rr||t>=bb||!ensure(id))continue;
  WorldArea*r=areas[id];animate_area(r);rasterize(id);if(!r->raster||!r->raster_priority)continue;
  const WorldArea*math_area=background_math_area(r);
  const uint32_t*overlay=math_area->background.math&0x22?outdoor_overlay(math_area):NULL;
  for(int y=t;y<bb;y++) {
   size_t source=(size_t)(y+camera_y-ay)*size+l+camera_x-ax,destination=(size_t)y*w+l;
   memcpy(canvas+destination,r->raster+source,(size_t)(rr-l)*4);
   memcpy(canvas_priority+destination,r->raster_priority+source,(size_t)(rr-l));
   if(overlay)outdoor_math_row(math_area,overlay,canvas+destination,canvas_priority+destination,rr-l,l+camera_x,y+camera_y);
  }
 }
 unsigned active_id=owner(rd16(0x8a));
 for(unsigned id=(unsigned)active_world;id<(unsigned)active_world+64;id++) {
  WorldArea*r=areas[id];if(!r||!r->valid)continue;
  if(id!=active_id||live_pieces_valid)for(unsigned i=r->piece_count;i--;)draw_piece(r,&r->pieces[i],w,h);
  for(WorldActorPool*p=r->pools;p;p=p->next)for(unsigned i=p->piece_count;i--;)draw_piece(r,&p->pieces[i],w,h);
 }
 /* Native OAM supplies Link, followers, local actors and items; world-space
  * projection removes the native scene rectangle and its 9-bit view limit. */
 WorldArea*r=areas[active_id];
 if(r&&live_pieces_valid)for(unsigned i=weapon_piece_count;i--;)draw_piece(r,&weapon_pieces[i],w,h);
 if(r&&live_pieces_valid)for(unsigned i=live_piece_count;i--;)draw_piece(r,&live_pieces[i],w,h);
 else if(r)for(int i=127;i>=0;i--) {
  unsigned off=0x800+(unsigned)i*4,xy=g_ram[off]|g_ram[off+1]<<8,cf=g_ram[off+2]|g_ram[off+3]<<8;
  unsigned ext=g_ram[0xa20+i]&3;
  unsigned y=xy>>8;if(y>=224)continue;
  int x=(xy&255)|((ext&1)<<8);if(x>=256)x-=512;
  WorldPiece p={(int16_t)(native_oam_x+x),(int16_t)(native_oam_y+y),
   (uint16_t)(cf&255),(uint8_t)(cf>>8),(uint8_t)((ext&2)?16:8)};
  draw_piece(r,&p,w,h);
 }
 if(native_map_transition()||outdoor_iris()||outdoor_walk()) {
  /* Fade the expanded scene while the original X-map changes modes. Its
   * stale BG1/2 tilemap is never displayed during the transition. BG3 is
   * already brightness-resolved by native scanout and is composed afterward. */
  unsigned brightness=(g_ram[0x13]&0x80)?0:g_ram[0x13]&15;
  if(brightness<15)for(size_t i=0;i<count;i++) {
   uint32_t p=canvas[i];unsigned r=((p>>16)&255)*brightness/15,g=((p>>8)&255)*brightness/15,b=(p&255)*brightness/15;
   canvas[i]=0xff000000u|(r<<16)|(g<<8)|b;
  }
 }
 draw_hud(w,h,dw,dh);
 if(outdoor_iris()&&(g_ram[0x1e]&0x16)) {
  /* Extend the native iris's progress over the actual expanded viewport.
   * Its horizontal radius is twice the vertical radius. Keep its center on
   * Link, and retain the native 18-step opening/closing cadence. */
  int radius=clamp((int)rd16(0x67c)+(rd16(0x67e)?-7:7),0,126);
  int cx=(int)rd16(0x22)+8-camera_x,cy=(int)rd16(0x20)+12-camera_y;
  int dx=cx>w-cx?cx:w-cx,dy=cy>h-cy?cy:h-cy;
  int64_t limit=((int64_t)dx*dx+4*(int64_t)dy*dy)*radius*radius;
  for(int y=0;y<h;y++)for(int x=0;x<w;x++) {
   int64_t xx=x-cx,yy=y-cy;
   if((xx*xx+4*yy*yy)*126*126>limit)canvas[(size_t)y*w+x]=0xff000000u;
  }
 }
 picture_width=w;picture_height=h;*width=w;*height=h;
 render_ms=(SDL_GetPerformanceCounter()-before)*1000.0/SDL_GetPerformanceFrequency();
 return canvas;
}
static bool isolation_test(void *opaque) {
 (void)opaque;g_ram[0x5432]^=0xff;g_ppu->vram[123]^=0xffff;
 g_cpu.A^=0x5678;g_cpu.master_cycles+=12345;WriteReg(0x2140,0x42);
 WriteReg(0x2105,0x1f);
 return true;
}
static bool isolation_abort(void *opaque) {
 (void)opaque;g_ram[0x5432]^=0xff;
 cpu_interrupt_context_enter();
 for(;;)RtlGuestScopeCheckpoint();
}
typedef struct TerrainProbe {int x[2],y,world;bool abort;} TerrainProbe;
static bool terrain_probe_scope(void *opaque) {
 TerrainProbe *t=opaque;
 for(unsigned k=0;k<2;k++) {
  if(!use_world_collision(t->x[k],t->y,t->world))return false;
  unsigned i=(unsigned)(t->y-collision_y)/16*64+(unsigned)(t->x[k]-collision_x)/16;
  wr16(0x2000+i*2,rd16(0x2000+i*2)^1);commit_collision();
 }
 if(t->abort)for(;;)RtlGuestScopeCheckpoint();
 return true;
}
static void terrain_probe(char *line,size_t length) {
 if(!playable()||active_world<0){snprintf(line,length,"{\"error\":\"need an active overworld\"}");return;}
 TerrainProbe t={{rd16(0x22),0},rd16(0x20),active_world,false};
 t.x[1]=t.x[0]<3072?t.x[0]+1024:t.x[0]-1024;
 for(unsigned k=0;k<2;k++)if(!prepare_collision(t.x[k],t.y,t.world,true)) {
  snprintf(line,length,"{\"error\":\"terrain probe preparation failed\"}");return;
 }
 uint16_t *tile[2];uint16_t before[2];WorldArea *area[2];bool dirty[2];
 for(unsigned k=0;k<2;k++) {
  tile[k]=world_tile(t.x[k],t.y,t.world);before[k]=*tile[k];
  area[k]=areas[owner((unsigned)(t.y/512*8+t.x[k]/512+t.world))];dirty[k]=area[k]->dirty;
 }
 size_t cap=RtlRollbackSnapshotBound();uint8_t *a=malloc(cap),*b=malloc(cap);
 size_t n=a?RtlNetplaySnapshotToMemory(a,cap):0;uint64_t gen=RtlStateGeneration();
 bool commit=n&&run_terrain_scope(terrain_probe_scope,&t,1000,t.world);
 for(unsigned k=0;k<2;k++)commit=commit&&*tile[k]==(uint16_t)(before[k]^1);
 for(unsigned k=0;k<2;k++){*tile[k]=before[k];area[k]->dirty=dirty[k];}
 t.abort=true;bool abort=n&&!run_terrain_scope(terrain_probe_scope,&t,10,t.world);
 for(unsigned k=0;k<2;k++)abort=abort&&*tile[k]==before[k]&&area[k]->dirty==dirty[k];
 /* Restore the fixture even when a probe fails, before returning to play. */
 for(unsigned k=0;k<2;k++){*tile[k]=before[k];area[k]->dirty=dirty[k];}
 size_t m=b?RtlNetplaySnapshotToMemory(b,cap):0;
 bool exact=n&&n==m&&!memcmp(a,b,n)&&gen==RtlStateGeneration();free(a);free(b);
 snprintf(line,length,"{\"commit\":%s,\"abort\":%s,\"restore_exact\":%s}",commit?"true":"false",abort?"true":"false",exact?"true":"false");
}
static bool floor_at(int wx,int wy,int world) {
 uint16_t*p=world_tile(wx,wy,world);if(!p||*p>=3752)return false;
 unsigned q=((unsigned)(wy&8)>>2)|((unsigned)(wx&8)>>3);
 const uint8_t*map8=RomPtr(0x0f8000+*p*8+q*2);
 unsigned tile=(map8[0]|map8[1]<<8)&511;
 return RomPtr(0x0e9459)[tile]==0;
}
void ZeldaWorldAttachWindow(SDL_Window*window) {world_window=window;}
static void ui_key(SDL_Keycode key) {
 /* SDL_Event is a union: {0} need not initialize its padding, including
  * the modifier/repeat fields of a different member. Clear every byte. */
 SDL_Event e;SDL_zero(e);e.type=SDL_KEYDOWN;
 e.key.windowID=world_window?SDL_GetWindowID(world_window):0;
#if defined(SNESRECOMP_SDL3)
 e.key.key=key;e.key.scancode=SDL_GetScancodeFromKey(key,NULL);e.key.down=true;
#else
 e.key.keysym.sym=key;e.key.keysym.scancode=SDL_GetScancodeFromKey(key);e.key.state=SDL_PRESSED;
#endif
 SDL_PushEvent(&e);e.type=SDL_KEYUP;
#if defined(SNESRECOMP_SDL3)
 e.key.down=false;
#else
 e.key.state=SDL_RELEASED;
#endif
 SDL_PushEvent(&e);
}
bool ZeldaWorldPollUI(bool paused) {
 ui_paused=paused;
 /* The host pause loop does not run FrameEnd. Keep the prepared playtest
  * controls available at this idle main-thread boundary while paused. */
 if(paused)service_commands();
 if(ui_pause_request>=0) {
  bool target=ui_pause_request!=0;ui_pause_request=-1;
  if(target!=paused)return true;
 }
 if(ui_resume_deadline&&SDL_GetPerformanceCounter()>=ui_resume_deadline) {
  ui_resume_deadline=0;fprintf(stderr,"[world-ui] scheduled host resume\n");return true;
 }
 return false;
}
static bool prepare_edge(unsigned id,const char*dir,unsigned*next,int*px,int*py) {
 id=owner(id);if(!ensure(id))return false;
 int ax=(id&7)*512,ay=((id&63)>>3)*512,size=(int)area_size(id),dx=0,dy=0;
 if(!strcmp(dir,"east"))dx=1;else if(!strcmp(dir,"west"))dx=-1;
 else if(!strcmp(dir,"south"))dy=1;else if(!strcmp(dir,"north"))dy=-1;else return false;
 for(int along=48;along<size-48;along+=16) {
  int ex=dx?(dx>0?ax+size:ax):ax+along,ey=dy?(dy>0?ay+size:ay):ay+along;
  int tx=ex+(dx<0?-1:0),ty=ey+(dy<0?-1:0);
  if(tx<0||tx>=4096||ty<0||ty>=4096)continue;
  unsigned dest=owner((unsigned)(ty/512*8+tx/512+(id&64)));
  if(dest==id||!ensure(dest))continue;
  bool good=true;
  for(int a=-40;a<=40&&good;a+=8)for(int b=-8;b<=8;b+=8)
    if(!floor_at(ex+(dx?a:b),ey+(dy?a:b),id&64)){good=false;break;}
  if(!good)continue;
  int x=dx?ex-dx*36-8:ex-8,y=dy?ey-dy*36-16:ey-16;
  wr16(0x22,x);wr16(0x20,y);wr16(0x49,0);g_ram[0x2e4]=0;
  /* The initial disposable save is the prologue. Positioning elsewhere must
   * also leave its AsleepInBed handler (22); this is an explicit QA assist. */
  g_ram[0x5d]=0;g_ram[0x37b]=0;
  if(!adopt_area(id,false))return false;
  last_area=(int)id;active_world=id&64;collision_window=false;
  *next=dest;*px=x;*py=y;return true;
 }
 return false;
}
static int command(const char *cmd,const char *args,DebugServerGameSendLine send) {
 char line[4096];
 if(!strcmp(cmd,"world")) {
  unsigned actors=0;uint64_t ticks=0;
  for(unsigned i=0;i<ZW_AREAS;i++)if(areas[i]&&areas[i]->valid){
   ticks+=areas[i]->ticks;for(unsigned k=0;k<16;k++)actors+=areas[i]->ram[0xdd0+k]!=0;
   for(WorldActorPool*p=areas[i]->pools;p;p=p->next){ticks+=p->ticks;for(unsigned k=0;k<16;k++)actors+=p->ram[0xdd0+k]!=0;}
  }
  snprintf(line,sizeof line,"{\"enabled\":%s,\"atlas\":%s,\"zoom\":%d,\"decoded\":%llu,\"failures\":%llu,\"decode_ms\":%.3f,\"simulation_ms\":%.3f,\"render_ms\":%.3f,\"actors\":%u,\"neighbor_ticks\":%llu,\"actor_hooks\":%llu,\"width\":%d,\"height\":%d,\"camera\":[%d,%d],\"module\":%u,\"sub\":%u,\"room\":%u,\"area\":%u,\"x\":%u,\"y\":%u}",enabled?"true":"false",atlas?"true":"false",zoom,(unsigned long long)decoded,(unsigned long long)failures,decode_ms,simulation_ms,render_ms,actors,(unsigned long long)ticks,(unsigned long long)actor_hooks,picture_width,picture_height,camera_x,camera_y,g_ram[0x10],g_ram[0x11],rd16(0xa0),rd16(0x8a),rd16(0x22),rd16(0x20));
  size_t end=strlen(line);snprintf(line+end-1,sizeof line-end+1,",\"handoffs\":%llu,\"paused\":%s}",(unsigned long long)handoffs,ui_paused?"true":"false");
 }else if(!strcmp(cmd,"world_ui")) {
  /* Process-local SDL events exercise the actual input/presentation loop.
   * This never synthesizes desktop input or changes another window. */
  int w,h;
  if(!strcmp(args,"f4"))ui_key(SDLK_F4);
  else if(!strcmp(args,"pause"))ui_pause_request=1;
  else if(!strcmp(args,"resume"))ui_pause_request=0;
  else if(!strcmp(args,"gpu-capture")&&g_config.output_method==kOutputMethod_OpenGL)
   OpenGLRenderer_RequestScreenshot();
  else if(!strcmp(args,"wheel-up")||!strcmp(args,"wheel-down")) {
   SDL_Event e;SDL_zero(e);e.type=SDL_MOUSEWHEEL;e.wheel.y=!strcmp(args,"wheel-up")?1:-1;SDL_PushEvent(&e);
  }else if(sscanf(args,"pause-resize %d %d",&w,&h)==2&&world_window&&w>=240&&h>=240&&w<=4096&&h<=4096) {
   ui_resume_deadline=SDL_GetPerformanceCounter()+SDL_GetPerformanceFrequency()*5;
   SDL_SetWindowSize(world_window,w,h);ui_key(SDLK_p);
  }else if(sscanf(args,"resize %d %d",&w,&h)==2&&world_window&&w>=240&&h>=240&&w<=4096&&h<=4096) {
   SDL_SetWindowSize(world_window,w,h);
  }else {send("{\"error\":\"use f4, wheel-up, wheel-down or pause-resize W H (resumes after 5s)\"}");return 1;}
  snprintf(line,sizeof line,"{\"ok\":true,\"process_local_ui_event\":true}");
 }else if(!strcmp(cmd,"world_edge")) {
  unsigned id=0,next=0;int x=0,y=0;char dir[16];
  bool ok=sscanf(args,"%u %15s",&id,dir)==2&&id<128&&playable()&&prepare_edge(id,dir,&next,&x,&y);
  snprintf(line,sizeof line,"{\"ok\":%s,\"from\":%u,\"to\":%u,\"x\":%d,\"y\":%d,\"assisted_position_only\":true}",ok?"true":"false",id,next,x,y);
 }else if(!strcmp(cmd,"world_animation")) {
  unsigned id=owner(rd16(0x8a));if(args&&*args)sscanf(args,"%u",&id);
  if(id>=ZW_AREAS){send("{\"error\":\"invalid area\"}");return 1;}
  WorldArea*r=areas[owner(id)];
  snprintf(line,sizeof line,"{\"area\":%u,\"source\":%u,\"destination\":%u,\"phase\":%u,\"countdown\":%u,\"live_vram\":\"%016llx\",\"cached_vram\":\"%016llx\",\"live_frames\":[\"%016llx\",\"%016llx\",\"%016llx\"],\"cached_frames\":[\"%016llx\",\"%016llx\",\"%016llx\"]}",owner(id),rd16(0xadc),rd16(0x134),rd16(0xc00f),rd16(0xc00d),(unsigned long long)digest_bytes((uint8_t*)(g_ppu->vram+0x3c00),0x400),(unsigned long long)(r?digest_bytes((uint8_t*)(r->vram+0x3c00),0x400):0),
   (unsigned long long)digest_bytes(g_ram+0xa680,0x400),(unsigned long long)digest_bytes(g_ram+0xaa80,0x400),(unsigned long long)digest_bytes(g_ram+0xae80,0x400),
   (unsigned long long)(r?digest_bytes(r->ram+0xa680,0x400):0),(unsigned long long)(r?digest_bytes(r->ram+0xaa80,0x400):0),(unsigned long long)(r?digest_bytes(r->ram+0xae80,0x400):0));
 }else if(!strcmp(cmd,"world_line")) {
  int x,y,dx=0,dy=0;char dir[16];
  if(active_world<0||sscanf(args,"%d %d %15s",&x,&y,dir)!=3||x<0||x>=4096||y<0||y>=4096) {
   send("{\"error\":\"use world x y and east/west/north/south\"}");return 1;
  }
  if(!strcmp(dir,"east"))dx=8;else if(!strcmp(dir,"west"))dx=-8;
  else if(!strcmp(dir,"south"))dy=8;else if(!strcmp(dir,"north"))dy=-8;
  else {send("{\"error\":\"unknown direction\"}");return 1;}
  char attrs[1025],tiles[2049];unsigned count=0;
  for(int wx=x,wy=y;wx>=0&&wx<4096&&wy>=0&&wy<4096;wx+=dx,wy+=dy) {
   if(!ensure((unsigned)(wy/512*8+wx/512+active_world))){send("{\"error\":\"native decode failed\"}");return 1;}
   uint16_t*p=world_tile(wx,wy,active_world);unsigned mt=p?*p:0;
   unsigned q=((unsigned)(wy&8)>>2)|((unsigned)(wx&8)>>3);
   const uint8_t*map8=RomPtr(0x0f8000+(mt<3752?mt:0)*8+q*2);
   unsigned tile=(map8[0]|map8[1]<<8)&511;
   snprintf(attrs+count*2,3,"%02x",RomPtr(0x0e9459)[tile]);snprintf(tiles+count*4,5,"%04x",mt);count++;
  }
  snprintf(line,sizeof line,"{\"world\":%d,\"x\":%d,\"y\":%d,\"dx\":%d,\"dy\":%d,\"count\":%u,\"attrs\":\"%s\",\"map16\":\"%s\",\"read_only_content\":true}",active_world,x,y,dx,dy,count,attrs,tiles);
 }else if(!strcmp(cmd,"world_dungeon_graph")) {
  unsigned root=rd16(0xa0);if(args&&*args)sscanf(args,"%u",&root);
  uint16_t rooms[ZD_ROOM_COUNT];unsigned count=dungeon_component(root,rooms);
  int n=snprintf(line,sizeof line,"{\"root\":%u,\"count\":%u,\"rooms\":[",root,count);
  for(unsigned i=0;i<count;i++)n+=snprintf(line+n,sizeof line-(size_t)n,"%s%u",i?",":"",rooms[i]);
  snprintf(line+n,sizeof line-(size_t)n,"],\"reciprocal_authored_doors\":true}");
 }else if(!strcmp(cmd,"world_dungeon_decode")) {
  unsigned id=rd16(0xa0);if(args&&*args)sscanf(args,"%u",&id);
  if(id>=ZD_ROOM_COUNT){send("{\"error\":\"room must be 0..319\"}");return 1;}
  WorldArea*r=calloc(1,sizeof(*r));Decode d={id,r,NULL};
  size_t cap=RtlRollbackSnapshotBound();uint8_t*a=malloc(cap),*b=malloc(cap);
  size_t n=a?RtlNetplaySnapshotToMemory(a,cap):0;uint64_t generation=RtlStateGeneration();
  bool ok=r&&n&&b&&RtlGuestScopeRun(decode_dungeon_scope,&d,10000000);
  size_t m=b?RtlNetplaySnapshotToMemory(b,cap):0;
  bool exact=n&&n==m&&!memcmp(a,b,n)&&generation==RtlStateGeneration();
  unsigned actors=0;if(r)for(unsigned k=0;k<16;k++)actors+=r->ram[0xdd0+k]!=0;
  snprintf(line,sizeof line,"{\"ok\":%s,\"id\":%u,\"restore_exact\":%s,\"last_call\":%u,\"actors\":%u,\"map8\":\"%016llx\",\"bg1\":\"%016llx\",\"vram\":\"%016llx\",\"palette\":\"%016llx\"}",
   ok?"true":"false",id,exact?"true":"false",last_call,actors,
   (unsigned long long)(r?digest_bytes((const uint8_t*)r->tiles,sizeof r->tiles):0),
   (unsigned long long)(r?digest_bytes(r->ram+0x4000,8192):0),
   (unsigned long long)(r?digest_bytes((const uint8_t*)r->vram,sizeof r->vram):0),
   (unsigned long long)(r?digest_bytes((const uint8_t*)r->palette,sizeof r->palette):0));
  size_t end=strlen(line);
  snprintf(line+end-1,sizeof line-end+1,",\"stairs\":[%u,%u,%u,%u]}",
   r?(unsigned)(r->ram[0x6b0]|r->ram[0x6b1]<<8):0,
   r?(unsigned)(r->ram[0x6b2]|r->ram[0x6b3]<<8):0,
   r?(unsigned)(r->ram[0x6b4]|r->ram[0x6b5]<<8):0,
   r?(unsigned)(r->ram[0x6b6]|r->ram[0x6b7]<<8):0);
  free(r);free(a);free(b);
 }else if(!strcmp(cmd,"world_area")) {
  unsigned id=0,page=0;if(sscanf(args,"%u %u",&id,&page)<1||id>=ZW_AREAS||!areas[owner(id)]){send("{\"error\":\"area not initialized\"}");return 1;}
  WorldArea*r=areas[owner(id)];unsigned authored=0,loaded=0;
  for(unsigned i=0;i<(id<ZW_OUTDOOR_AREAS?4096:0);i++)if(r->ram[0x1df80+i]){authored++;loaded+=(r->ram[0x1ef80+(i>>3)]&(0x80>>(i&7)))!=0;}
  WorldActorPool*pool=r->pools;for(unsigned k=1;k<page&&pool;k++)pool=pool->next;
  if(page&&!pool){send("{\"error\":\"actor pool not initialized\"}");return 1;}
  uint8_t*ar=page?pool->ram:r->ram;uint64_t ticks=page?pool->ticks:r->ticks;
  int n=snprintf(line,sizeof line,"{\"id\":%u,\"pool\":%u,\"pools\":%u,\"ticks\":%llu,\"authored_spawns\":%u,\"loaded_spawns\":%u,\"actors\":[",owner(id),page,1+pool_count(r),(unsigned long long)ticks,authored,loaded);bool first=true;
  for(unsigned k=0;k<16;k++)if(ar[0xdd0+k]) {
   n+=snprintf(line+n,sizeof line-(size_t)n,"%s{\"slot\":%u,\"type\":%u,\"state\":%u,\"x\":%u,\"y\":%u,\"timer\":%u,\"health\":%u,\"hit_timer\":%u,\"pending_damage\":%u,\"C\":%u,\"direction\":%u,\"weapon_hit\":%u,\"B\":%u,\"stun\":%u,\"wall_collision\":%u}",first?"":",",k,ar[0xe20+k],ar[0xdd0+k],ar[0xd10+k]|ar[0xd30+k]<<8,ar[0xd00+k]|ar[0xd20+k]<<8,ar[0xdf0+k],ar[0xe50+k],ar[0xef0+k],ar[0xce2+k],ar[0xdb0+k],ar[0xde0+k],ar[0xbb0+k],ar[0xda0+k],ar[0xb58+k],ar[0xe70+k]);first=false;
  }
  snprintf(line+n,sizeof line-(size_t)n,"]}");
 }else if(!strcmp(cmd,"world_qa_position")) {
  int x,y;
  if(sscanf(args,"%d %d",&x,&y)!=2||!playable()||x < -1||y < -1||x>4081||y>4081) {
   send("{\"error\":\"use overworld coordinates -1..4081 for an assisted edge setup\"}");return 1;
  }
  unsigned id=owner(ZeldaWorldCell(x,y,(unsigned)active_world));
  if(!ensure(id)){send("{\"error\":\"could not initialize target area\"}");return 1;}
  wr16(0x22,(uint16_t)x);wr16(0x20,(uint16_t)y);g_ram[0x5d]=g_ram[0x30]=g_ram[0x31]=0;
  if(!adopt_area(id,false)){send("{\"error\":\"could not adopt target area\"}");return 1;}
  last_area=(int)id;collision_window=false;
  snprintf(line,sizeof line,"{\"ok\":true,\"assisted_position_only\":true,\"area\":%u}",id);
 }else if(!strcmp(cmd,"world_qa_equipment")) {
  /* Disposable encounter setup only; no actor damage/death or reward flag. */
  g_ram[0xf359]=1;g_ram[0xf35a]=1;g_ram[0xf36c]=g_ram[0xf36d]=0xa0;
  g_ram[0x5d]=g_ram[0x31f]=g_ram[0x4d]=g_ram[0x46]=g_ram[0x373]=0;
  g_ram[0x37b]=!strcmp(args,"protected");
  if(!strcmp(args,"demo")) {
   /* Disposable owner demo loadout; story/quest completion is untouched. */
   g_ram[0xf359]=2;g_ram[0xf35a]=2;g_ram[0xf35b]=1;
   g_ram[0xf354]=2;g_ram[0xf355]=g_ram[0xf356]=g_ram[0xf357]=1;g_ram[0xf353]=2;
   g_ram[0xf34b]=1;g_ram[0xf36e]=0x80;
  }
  snprintf(line,sizeof line,"{\"ok\":true,\"assisted_equipment\":true,\"protect_player\":%s}",g_ram[0x37b]?"true":"false");
 }else if(!strcmp(cmd,"world_qa_loose_pickup")) {
  unsigned id,k;
  if(sscanf(args,"%u %u",&id,&k)!=2||id>=128||k>=16||!areas[owner(id)]||
    areas[owner(id)]->ram[0xe20+k]<0xd8||areas[owner(id)]->ram[0xe20+k]>=0xe5) {
   send("{\"error\":\"use an existing ordinary native pickup\"}");return 1;
  }
  areas[owner(id)]->ram[0xe90+k]=0;
  snprintf(line,sizeof line,"{\"ok\":true,\"bypassed_hidden_pickup_prerequisite\":true}");
 }else if(!strcmp(cmd,"world_qa_item")) {
  unsigned item=!strcmp(args,"bombs")?1:!strcmp(args,"boomerang")?2:!strcmp(args,"bow")?3:!strcmp(args,"firerod")?5:!strcmp(args,"icerod")?6:!strcmp(args,"hookshot")?14:!strcmp(args,"bombos")?15:!strcmp(args,"ether")?16:!strcmp(args,"quake")?17:!strcmp(args,"somaria")?18:!strcmp(args,"mirror")?20:0;
  if(!item){send("{\"error\":\"use bombs, boomerang, bow, firerod, icerod, hookshot, somaria or mirror\"}");return 1;}
  g_ram[0x303]=g_ram[0x304]=(uint8_t)item;
  g_ram[0xf340]=2;g_ram[0xf341]=g_ram[0xf342]=1;g_ram[0xf343]=10;g_ram[0xf377]=50;
  if(item==20)g_ram[0xf353]=2;
  if(item==5||item==6||item==18){g_ram[0xf345]=g_ram[0xf346]=g_ram[0xf350]=1;g_ram[0xf36e]=0x80;}
  if(item==14)g_ram[0xf342]=1;
  if(item>=15&&item<=17){g_ram[0xf347]=g_ram[0xf348]=g_ram[0xf349]=1;g_ram[0xf36e]=0x80;g_ram[0xf359]=2;}
  snprintf(line,sizeof line,"{\"ok\":true,\"assisted_inventory_selection\":%u}",item);
 }else if(!strcmp(cmd,"world_place_actor")) {
  unsigned id,k,x,y,dir=4,page=0;
  if(sscanf(args,"%u %u %u %u %u %u",&id,&k,&x,&y,&dir,&page)<4||id>=ZW_AREAS||k>=16||x>=(id<128?4096:8192)||y>=(id<128?4096:10240)||!ensure(id)) {
   send("{\"error\":\"need an initialized native actor and valid world coordinates\"}");return 1;
  }
  uint8_t*p=areas[owner(id)]->ram;
  if(page) {
   WorldActorPool*pool=areas[owner(id)]->pools;for(unsigned i=1;i<page&&pool;i++)pool=pool->next;
   if(!pool){send("{\"error\":\"actor pool not initialized\"}");return 1;}p=pool->ram;
  }
  if(!p[0xdd0+k]){send("{\"error\":\"actor slot is empty\"}");return 1;}
  p[0xd10+k]=(uint8_t)x;p[0xd30+k]=(uint8_t)(x>>8);p[0xd00+k]=(uint8_t)y;p[0xd20+k]=(uint8_t)(y>>8);
  if(dir<4)p[0xde0+k]=p[0xeb0+k]=(uint8_t)dir;
  if(!page&&(playable()||dungeon_playable())&&owner(id)==native_area()) {
   g_ram[0xd10+k]=(uint8_t)x;g_ram[0xd30+k]=(uint8_t)(x>>8);g_ram[0xd00+k]=(uint8_t)y;g_ram[0xd20+k]=(uint8_t)(y>>8);
   if(dir<4)g_ram[0xde0+k]=g_ram[0xeb0+k]=(uint8_t)dir;
  }
  snprintf(line,sizeof line,"{\"ok\":true,\"pool\":%u,\"assisted_position\":true,\"assisted_facing\":%s}",page,dir<4?"true":"false");
 }else if(!strcmp(cmd,"world_player")) {
  int n=snprintf(line,sizeof line,"{\"health\":%u,\"pending_damage\":%u,\"invulnerability\":%u,\"recoil_timer\":%u,\"aux_state\":%u,\"sword\":%u,\"sword_frame\":%u,\"bombs\":%u,\"bomb_filler\":%u,\"arrows\":%u,\"rupees\":%u,\"rupee_goal\":%u,\"ancillas\":[",g_ram[0xf36d],g_ram[0x373],g_ram[0x31f],g_ram[0x46],g_ram[0x4d],g_ram[0xf359],g_ram[0x3c],g_ram[0xf343],g_ram[0xf375],g_ram[0xf377],rd16(0xf362),rd16(0xf360));
  bool first=true;for(unsigned k=0;k<10;k++)if(g_ram[0xc4a+k]) {
   const ArrowTarget*t=k<5?&arrow_targets[k]:NULL;
   n+=snprintf(line+n,sizeof line-(size_t)n,"%s{\"slot\":%u,\"type\":%u,\"x\":%u,\"y\":%u,\"timer\":%u,\"stage\":%u,\"fuse\":%u,\"target_valid\":%s,\"target\":[%u,%u,%u]}",first?"":",",k,g_ram[0xc4a+k],g_ram[0xc04+k]|((unsigned)g_ram[0xc18+k]<<8),g_ram[0xbfa+k]|((unsigned)g_ram[0xc0e + k]<<8),g_ram[0xc68+k],g_ram[0xc5e + k],g_ram[0x39f+k],t&&t->valid?"true":"false",t?t->area:0,t?t->pool:0,t?t->slot:0);first=false;
  }n+=snprintf(line+n,sizeof line-(size_t)n,"],\"weapon_pieces\":%u,\"player_layer\":%u,\"player_handler\":%u,\"player_bits\":%u,\"player_pose\":%u,\"portals\":[",weapon_piece_count,g_ram[0xee],g_ram[0x5d],g_ram[0x3a],g_ram[0x2e9]);
  first=true;for(unsigned k=0;k<16;k++)if(g_ram[0xdd0+k]&&g_ram[0xe20+k]==0x6c) {
   n+=snprintf(line+n,sizeof line-(size_t)n,"%s{\"slot\":%u,\"x\":%u,\"y\":%u,\"A\":%u,\"B\":%u,\"layer\":%u,\"state\":%u,\"flags2\":%u}",first?"":",",k,g_ram[0xd10+k]|g_ram[0xd30+k]<<8,g_ram[0xd00+k]|g_ram[0xd20+k]<<8,g_ram[0xd90+k],g_ram[0xda0+k],g_ram[0xf20+k],g_ram[0xdd0+k],g_ram[0xe40+k]);first=false;
  }snprintf(line+n,sizeof line-(size_t)n,"]}");
 }else if(!strcmp(cmd,"world_view")) {
  atlas=!strcmp(args,"atlas");if(!strcmp(args,"off"))enabled=false;else enabled=true;
  snprintf(line,sizeof line,"{\"ok\":true}");
 }else if(!strcmp(cmd,"world_replay")) {
  int n=60;unsigned mask=0;sscanf(args,"%d %x",&n,&mask);
  if(n<1||n>600||mask>0xfff||replay.phase==1||replay.phase==2||replay.phase==3){send("{\"error\":\"replay needs 1..600 frames, a 12-bit input mask and an idle probe\"}");return 1;}
  memset(&replay,0,sizeof replay);replay.phase=1;replay.n=n;replay.inputs=mask;replay.first_bad=-1;
  snprintf(line,sizeof line,"{\"ok\":true,\"frames\":%d,\"input_mask\":%u}",n,mask);
 }else if(!strcmp(cmd,"world_replay_status")) {
  snprintf(line,sizeof line,"{\"phase\":%d,\"frames\":%d,\"index\":%d,\"first_mismatch_frame\":%d,\"final_equal\":%s,\"first_diff\":%zu,\"expected\":{\"all\":\"%016llx\",\"core\":\"%016llx\",\"world\":\"%016llx\"},\"actual\":{\"all\":\"%016llx\",\"core\":\"%016llx\",\"world\":\"%016llx\"}}",replay.phase,replay.n,replay.index,replay.first_bad,replay.final_equal?"true":"false",replay.first_diff,(unsigned long long)replay.expected.all,(unsigned long long)replay.expected.core,(unsigned long long)replay.expected.world,(unsigned long long)replay.actual.all,(unsigned long long)replay.actual.core,(unsigned long long)replay.actual.world);
 }else if(!strcmp(cmd,"world_qa_overworld")) {
  /* Assisted setup using the original dungeon exit loader, not a claim of
   * walking through that exit. Main-thread transaction avoids torn loader
   * variables from background write_ram commands. Eastern Palace room C9. */
  unsigned room=0xc9;if(args&&*args)sscanf(args,"%u",&room);
  if(room>=0x100){send("{\"error\":\"use an audited native exit room below 256\"}");return 1;}
  const uint8_t*exit_rooms=RomPtr(0x02dd8a),*exit_screens=RomPtr(0x02de28);int exit=-1;
  for(int k=78;k>=0;k--)if((exit_rooms[k*2]|exit_rooms[k*2+1]<<8)==room){exit=k;break;}
  if(exit<0){send("{\"error\":\"room has no native exit-table entry\"}");return 1;}
  wr16(0xa0,room);g_ram[0xf3c5]=3;g_ram[0xf36c]=g_ram[0xf36d]=0xa0;
  g_ram[0xf3ca]=exit_screens[exit]&64;
  if(g_ram[0xf3ca])g_ram[0xf357]=1;
  g_ram[0x2e4]=g_ram[0xfc1]=g_ram[0x5d]=0;
  g_ram[0x10]=8;g_ram[0x11]=g_ram[0xb0]=0;
  snprintf(line,sizeof line,"{\"ok\":true,\"assisted_exit_loader\":%u,\"assisted_world_setup\":true,\"native_area\":%u}",room,exit_screens[exit]);
 }else if(!strcmp(cmd,"world_decode")) {
  size_t cap=RtlRollbackSnapshotBound();uint8_t*a=malloc(cap),*b=malloc(cap);
  size_t n=a?RtlNetplaySnapshotToMemory(a,cap):0;
  unsigned id=0;bool ok=sscanf(args,"%u",&id)==1&&id<128&&ensure(id);
  size_t m=b?RtlNetplaySnapshotToMemory(b,cap):0;
  /* Decoding intentionally adds a world record. Compare the core guest,
   * excluding the title's growing cache and snapshot-guard prefix. */
  size_t core=RtlSnapshotGuestSize(NULL),prefix=enabled?48:0;
  bool exact=n>=prefix+core&&m>=prefix+core&&core&&!memcmp(a+prefix,b+prefix,core);size_t diff=0;
  if(n>=prefix+core&&m>=prefix+core)for(;diff<core&&a[prefix+diff]==b[prefix+diff];diff++);
  free(a);free(b);
  snprintf(line,sizeof line,"{\"ok\":%s,\"id\":%u,\"restore_exact\":%s,\"first_diff\":%zu,\"last_call\":%u}",ok?"true":"false",id,exact?"true":"false",diff,last_call);
 }else if(!strcmp(cmd,"world_terrain")) {
  terrain_probe(line,sizeof line);
 }else if(!strcmp(cmd,"world_isolation")) {
  size_t cap=RtlRollbackSnapshotBound();uint8_t*a=malloc(cap),*b=malloc(cap);bool ok=false,aborted=false;
  if(a&&b){size_t n=RtlNetplaySnapshotToMemory(a,cap);uint64_t gen=RtlStateGeneration();
   bool ran=RtlGuestScopeRun(isolation_test,NULL,1000);size_t m=RtlNetplaySnapshotToMemory(b,cap);
   ok=ran&&n&&n==m&&!memcmp(a,b,n)&&gen==RtlStateGeneration();
   bool ran_abort=RtlGuestScopeRun(isolation_abort,NULL,10);m=RtlNetplaySnapshotToMemory(b,cap);
   aborted=!ran_abort&&n&&n==m&&!memcmp(a,b,n)&&gen==RtlStateGeneration();}
  free(a);free(b);snprintf(line,sizeof line,"{\"restore_exact\":%s,\"abort_exact\":%s,\"idle\":%s,\"depth\":%d,\"interrupt\":%d}",ok?"true":"false",aborted?"true":"false",interp_bridge_guest_scope_idle()?"true":"false",g_recomp_stack_top,cpu_interrupt_context_active());
 }else return 0;
 send(line);return 1;
}
static void save_reply(const char *line) {
 snprintf(command_reply,sizeof command_reply,"%s",line);
}
static void service_commands(void) {
 if(!command_mutex)return;
 SDL_LockMutex(command_mutex);
 if(command_pending) {
  if(!command(pending_command,pending_args,save_reply))
    save_reply("{\"error\":\"unknown world command\"}");
  command_pending=false;command_ready=true;
 }
 SDL_UnlockMutex(command_mutex);
}
static int queued_command(const char *cmd,const char *args,DebugServerGameSendLine send) {
 if(strcmp(cmd,"world_terrain")&&strcmp(cmd,"world")&&strcmp(cmd,"world_area")&&strcmp(cmd,"world_dungeon_graph")&&strcmp(cmd,"world_dungeon_decode")&&strcmp(cmd,"world_edge")&&strcmp(cmd,"world_animation")&&strcmp(cmd,"world_line")&&strcmp(cmd,"world_view")&&strcmp(cmd,"world_decode")&&strcmp(cmd,"world_isolation")&&strcmp(cmd,"world_qa_overworld")&&strcmp(cmd,"world_replay")&&strcmp(cmd,"world_replay_status")&&strcmp(cmd,"world_player")&&strcmp(cmd,"world_place_actor")&&strcmp(cmd,"world_qa_equipment")&&strcmp(cmd,"world_qa_item")&&strcmp(cmd,"world_qa_loose_pickup")&&strcmp(cmd,"world_qa_position")&&strcmp(cmd,"world_ui"))return 0;
 if(!command_mutex){send("{\"error\":\"world command queue unavailable\"}");return 1;}
 SDL_LockMutex(command_mutex);
 if(command_pending){SDL_UnlockMutex(command_mutex);send("{\"error\":\"world command busy\"}");return 1;}
 snprintf(pending_command,sizeof pending_command,"%s",cmd);
 snprintf(pending_args,sizeof pending_args,"%s",args?args:"");
 command_ready=false;command_pending=true;
 SDL_UnlockMutex(command_mutex);
 uint64_t start=SDL_GetPerformanceCounter();
 while((SDL_GetPerformanceCounter()-start)*1000/SDL_GetPerformanceFrequency()<5000) {
  char reply[4096];bool ready;
  SDL_LockMutex(command_mutex);ready=command_ready;
  if(ready)snprintf(reply,sizeof reply,"%s",command_reply);
  SDL_UnlockMutex(command_mutex);
  if(ready){send(reply);return 1;}
  SDL_Delay(1);
 }
 send("{\"error\":\"world command pending; game thread did not reach its frame boundary\"}");return 1;
}

/* Current-build, pointer-free world records. Derived terrain rasters are
 * rebuilt, while native OAM pieces are retained so a restored frame need not
 * advance actor AI merely to obtain its picture. No older schema migration. */
typedef struct WorldStateHeader {
 uint32_t magic,schema,count,record_bytes;
 int32_t world,last,zoom,atlas,camera_x,camera_y,oam_x,oam_y;
 uint64_t handoffs;
 uint32_t global_count,global_valid;
 WorldPiece global_pieces[1024];
 uint32_t weapon_count,weapon_reserved;
 WorldPiece weapon_pieces[1024];
 ArrowTarget arrow_targets[5];
 uint32_t hud_kind,hud_reserved;
 uint32_t hud_pixels[256*240];
} WorldStateHeader;
typedef struct WorldRecordHeader {
 uint32_t id,pieces,obsel,reserved;
 uint64_t ticks;
} WorldRecordHeader;
typedef struct WorldPoolHeader {uint64_t ticks;uint32_t pieces,reserved;} WorldPoolHeader;
enum { WORLD_STATE_MAGIC=0x3157335a };
static WorldArea *pending_areas[ZW_AREAS];
static WorldStateHeader pending_header;
static bool pending_load_ok;
typedef struct StateCount {SaveLoadInfo base;size_t bytes;uint8_t first[12];} StateCount;
static void count_state(SaveLoadInfo*sli,void*data,size_t n) {
 StateCount*c=(StateCount*)sli;
 if(c->bytes<sizeof c->first){size_t k=sizeof c->first-c->bytes;if(k>n)k=n;memcpy(c->first+c->bytes,data,k);}
 c->bytes+=n;
}
static StateCount execution_layout(void) {
 StateCount c={{count_state,NULL},0,{0}};
 RtlApuLock();RtlSaveExecutionState(&c.base);RtlApuUnlock();return c;
}
static size_t record_bytes(void) {
 return sizeof(WorldRecordHeader)+sizeof(WorldBackground)+sizeof(((WorldArea*)0)->ram)+sizeof(((WorldArea*)0)->vram)+
  sizeof(((WorldArea*)0)->palette)+sizeof(((WorldArea*)0)->tiles)+sizeof(((WorldArea*)0)->pieces)+sizeof(((WorldArea*)0)->interactive);
}
static size_t pool_bytes(void) {
 return sizeof(WorldPoolHeader)+sizeof(((WorldActorPool*)0)->ram)+sizeof(((WorldActorPool*)0)->pieces)+sizeof(((WorldActorPool*)0)->interactive);
}
static size_t world_state_bound(void) {
 return enabled?sizeof(WorldStateHeader)+ZW_OUTDOOR_AREAS*(record_bytes()+ZW_EXTRA_POOLS*pool_bytes())+ZD_ROOM_COUNT*record_bytes()+65536:0;
}
static void clear_pending(void) {
 for(unsigned i=0;i<ZW_AREAS;i++)if(pending_areas[i]) {
  free_pools(pending_areas[i]);free(pending_areas[i]->raster);free(pending_areas[i]->raster_priority);free(pending_areas[i]);pending_areas[i]=NULL;
 }
 pending_load_ok=false;
}
const char *ZeldaWorldStateIdentity(void) {return enabled?"alttp-world-v11":NULL;}
static void area_stream(SaveLoadInfo*sli,WorldArea*r) {
 sli->func(sli,&r->background,sizeof r->background);
 sli->func(sli,r->ram,sizeof r->ram);sli->func(sli,r->vram,sizeof r->vram);
 sli->func(sli,r->palette,sizeof r->palette);sli->func(sli,r->tiles,sizeof r->tiles);
 sli->func(sli,r->pieces,sizeof r->pieces);
 sli->func(sli,r->interactive,sizeof r->interactive);
}
static void pool_stream(SaveLoadInfo*sli,WorldActorPool*p) {
 sli->func(sli,p->ram,sizeof p->ram);sli->func(sli,p->pieces,sizeof p->pieces);
 sli->func(sli,p->interactive,sizeof p->interactive);
}
void ZeldaWorldStateSave(SaveLoadInfo*sli) {
 if(!enabled)return;
 WorldStateHeader h={WORLD_STATE_MAGIC,11,0,(uint32_t)record_bytes(),
  active_world,last_area,zoom,atlas,camera_x,camera_y,native_oam_x,native_oam_y,handoffs};
 h.global_count=live_piece_count;h.global_valid=live_pieces_valid;
 memcpy(h.global_pieces,live_pieces,live_piece_count*sizeof(*live_pieces));
 h.weapon_count=weapon_piece_count;memcpy(h.weapon_pieces,weapon_pieces,weapon_piece_count*sizeof(*weapon_pieces));
 memcpy(h.arrow_targets,arrow_targets,sizeof arrow_targets);
 h.hud_kind=hud_kind;memcpy(h.hud_pixels,hud_pixels,sizeof h.hud_pixels);
 for(unsigned i=0;i<ZW_AREAS;i++)h.count+=areas[i]&&areas[i]->valid;
 sli->func(sli,&h,sizeof h);
 for(unsigned i=0;i<ZW_AREAS;i++)if(areas[i]&&areas[i]->valid) {
  WorldArea*r=areas[i];WorldRecordHeader a={i,r->piece_count,r->obsel,(pool_count(r)<<1)|r->populated,r->ticks};
  sli->func(sli,&a,sizeof a);area_stream(sli,r);
  for(WorldActorPool*p=r->pools;p;p=p->next) {
   WorldPoolHeader ph={p->ticks,p->piece_count,0};sli->func(sli,&ph,sizeof ph);pool_stream(sli,p);
  }
 }
 RtlSaveExecutionState(sli);
}
bool ZeldaWorldStatePreflight(const void*data,size_t size) {
 if(!enabled)return true;
 clear_pending();
 size_t core=RtlSnapshotGuestSize(NULL);
 if(!core||core>size||size-core<sizeof(WorldStateHeader))return false;
 const uint8_t*p=(const uint8_t*)data+core;
 WorldStateHeader h;memcpy(&h,p,sizeof h);p+=sizeof h;
 if(h.magic!=WORLD_STATE_MAGIC||h.schema!=11||h.count>ZW_AREAS||h.record_bytes!=record_bytes()||
    (h.world!=-1&&h.world!=0&&h.world!=64&&h.world!=ZW_OUTDOOR_AREAS)||h.zoom<1||h.zoom>8||(h.atlas!=0&&h.atlas!=1)||
    h.last < -1||h.last>=ZW_AREAS||h.global_count>1024||h.global_valid>1||h.weapon_count>1024||h.weapon_reserved||h.hud_kind>WORLD_UI_DIALOGUE||h.hud_reserved)return false;
 for(unsigned j=0;j<h.global_count;j++) {
  unsigned n=h.global_pieces[j].size;if(n!=8&&n!=16&&n!=32&&n!=64)return false;
 }
 for(unsigned j=0;j<h.weapon_count;j++) {
  unsigned n=h.weapon_pieces[j].size;if(n!=8&&n!=16&&n!=32&&n!=64)return false;
 }
 for(unsigned k=0;k<5;k++) {
  const ArrowTarget*t=&h.arrow_targets[k];
  if(t->valid>1||(t->valid&&(t->area>=ZW_AREAS||owner(t->area)!=t->area||t->pool>ZW_EXTRA_POOLS||t->slot>=16)))return false;
 }
 StateCount exec=execution_layout();
 size_t expected=sizeof h+(size_t)h.count*record_bytes()+exec.bytes;
 if(size-core<expected)return false;
 const uint8_t*end=(const uint8_t*)data+size-exec.bytes;
 for(unsigned i=0;i<h.count;i++) {
  if((size_t)(end-p)<record_bytes())goto bad;
  WorldRecordHeader a;memcpy(&a,p,sizeof a);p+=sizeof a;
  if(a.id>=ZW_AREAS||owner(a.id)!=a.id||pending_areas[a.id]||a.pieces>1024||a.obsel>255||(a.reserved>>1)>ZW_EXTRA_POOLS||(a.id>=ZW_OUTDOOR_AREAS&&(a.reserved>>1)))goto bad;
  WorldArea*r=calloc(1,sizeof(*r));if(!r)goto bad;
  pending_areas[a.id]=r;r->size=area_size(a.id);r->ticks=a.ticks;r->piece_count=a.pieces;r->obsel=(uint8_t)a.obsel;
  memcpy(&r->background,p,sizeof r->background);p+=sizeof r->background;
  memcpy(r->ram,p,sizeof r->ram);p+=sizeof r->ram;
  memcpy(r->vram,p,sizeof r->vram);p+=sizeof r->vram;
  memcpy(r->palette,p,sizeof r->palette);p+=sizeof r->palette;
  memcpy(r->tiles,p,sizeof r->tiles);p+=sizeof r->tiles;
  memcpy(r->pieces,p,sizeof r->pieces);p+=sizeof r->pieces;
  memcpy(r->interactive,p,sizeof r->interactive);p+=sizeof r->interactive;
  for(unsigned k=0;k<16;k++)if(r->interactive[k]>256)goto bad;
  for(unsigned j=0;j<a.pieces;j++) {
   unsigned n=r->pieces[j].size;if(n!=8&&n!=16&&n!=32&&n!=64)goto bad;
  }
  r->valid=r->dirty=true;r->populated=(a.reserved&1)!=0;
  WorldActorPool**tail=&r->pools;
  for(unsigned k=0;k<(a.reserved>>1);k++) {
   if((size_t)(end-p)<pool_bytes())goto bad;
   WorldPoolHeader ph;memcpy(&ph,p,sizeof ph);p+=sizeof ph;
   if(ph.pieces>1024||ph.reserved)goto bad;
   WorldActorPool*pool=calloc(1,sizeof(*pool));if(!pool)goto bad;
   *tail=pool;tail=&pool->next;pool->ticks=ph.ticks;pool->piece_count=ph.pieces;
   memcpy(pool->ram,p,sizeof pool->ram);p+=sizeof pool->ram;
   memcpy(pool->pieces,p,sizeof pool->pieces);p+=sizeof pool->pieces;
   memcpy(pool->interactive,p,sizeof pool->interactive);p+=sizeof pool->interactive;
   for(unsigned j=0;j<16;j++)if(pool->interactive[j]>256)goto bad;
   for(unsigned j=0;j<ph.pieces;j++) {
    unsigned n=pool->pieces[j].size;if(n!=8&&n!=16&&n!=32&&n!=64)goto bad;
   }
  }
 }
 if(p!=end||(h.last>=0&&(!pending_areas[h.last]||area_world((unsigned)h.last)!=h.world))||
    memcmp(p,exec.first,sizeof exec.first))goto bad;
 for(unsigned k=0;k<5;k++)if(h.arrow_targets[k].valid) {
  const ArrowTarget*t=&h.arrow_targets[k];
  if(!pending_areas[t->area]||t->pool>pool_count(pending_areas[t->area]))goto bad;
 }
 pending_header=h;pending_load_ok=true;return true;
bad:
 clear_pending();return false;
}
void ZeldaWorldStateLoad(SaveLoadInfo*sli,uint32_t version) {
 (void)version;if(!enabled)return;
 if(!pending_load_ok)return;
 WorldStateHeader h;sli->func(sli,&h,sizeof h);
 for(unsigned i=0;i<h.count;i++) {
  WorldRecordHeader a;sli->func(sli,&a,sizeof a);
  WorldArea*r=pending_areas[a.id];area_stream(sli,r);
  for(WorldActorPool*p=r->pools;p;p=p->next) {
   WorldPoolHeader ph;sli->func(sli,&ph,sizeof ph);pool_stream(sli,p);
  }
 }
 pending_load_ok=RtlLoadExecutionState(sli);
}
void ZeldaWorldStateLoaded(uint32_t version) {
 (void)version;
 uint64_t old_failures=failures;
 ZeldaWorldReset();failures=old_failures;
 if(enabled&&pending_load_ok) {
  for(unsigned i=0;i<ZW_AREAS;i++){areas[i]=pending_areas[i];pending_areas[i]=NULL;}
  active_world=pending_header.world;last_area=pending_header.last;
  zoom=pending_header.zoom;atlas=pending_header.atlas!=0;
  camera_x=pending_header.camera_x;camera_y=pending_header.camera_y;
  native_oam_x=pending_header.oam_x;native_oam_y=pending_header.oam_y;
  handoffs=pending_header.handoffs;decoded=pending_header.count;
  live_piece_count=pending_header.global_count;live_pieces_valid=pending_header.global_valid!=0;
  memcpy(live_pieces,pending_header.global_pieces,live_piece_count*sizeof(*live_pieces));
  weapon_piece_count=pending_header.weapon_count;memcpy(weapon_pieces,pending_header.weapon_pieces,weapon_piece_count*sizeof(*weapon_pieces));
  memcpy(arrow_targets,pending_header.arrow_targets,sizeof arrow_targets);
  hud_kind=pending_header.hud_kind;memcpy(hud_pixels,pending_header.hud_pixels,sizeof pending_header.hud_pixels);
  held_transition_velocity=false;collision_window=false;
  RtlApplyExecutionState();ppu_rasterReset();
 }
 pending_load_ok=false;
}
static uint64_t digest_bytes(const uint8_t*p,size_t n) {
 uint64_t h=UINT64_C(14695981039346656037);
 for(size_t i=0;i<n;i++){h^=p[i];h*=UINT64_C(1099511628211);}return h;
}
static ReplayDigest replay_digest(const uint8_t*p,size_t n) {
 ReplayDigest d={digest_bytes(p,n),0,0,n};
 size_t prefix=enabled?48:0,core=RtlSnapshotGuestSize(NULL);
 if(prefix+core<=n)d.core=digest_bytes(p+prefix,core);
 if(enabled&&prefix+core+sizeof(WorldStateHeader)<=n) {
  WorldStateHeader h;memcpy(&h,p+prefix+core,sizeof h);
  StateCount exec=execution_layout();
  size_t bytes=n-prefix-core>=exec.bytes?n-prefix-core-exec.bytes:0;
  if(bytes<=n-prefix-core)d.world=digest_bytes(p+prefix+core,bytes);
 }
 return d;
}
static void replay_release(void) {
 free(replay.checkpoint);free(replay.scratch);free(replay.final);
 replay.checkpoint=replay.scratch=replay.final=NULL;
}
void ZeldaWorldHardwareReset(void) {
 /* A user reset cancels a developer replay. Loading its current-build
  * checkpoint still uses StateLoaded and must not cancel that replay. */
 replay_release();memset(&replay,0,sizeof replay);ui_resume_deadline=0;
 ZeldaWorldReset();
}
static void replay_boundary(uint32_t*inputs) {
 if(replay.phase<1||replay.phase>3)return;
 if(replay.phase==1) {
  replay.cap=RtlRollbackSnapshotBound();
  replay.checkpoint=malloc(replay.cap);replay.scratch=malloc(replay.cap);
  if(!replay.checkpoint||!replay.scratch)goto fail;
  replay.checkpoint_bytes=RtlNetplaySnapshotToMemory(replay.checkpoint,replay.cap);
  if(!replay.checkpoint_bytes)goto fail;
  replay.inputs|=*inputs&0xc0000000u;replay.phase=2;replay.index=0;
 }else {
  size_t bytes=RtlNetplaySnapshotToMemory(replay.scratch,replay.cap);
  if(!bytes)goto fail;
  ReplayDigest d=replay_digest(replay.scratch,bytes);
  if(replay.phase==2) {
   replay.digests[replay.index++]=d;
   if(replay.index==replay.n) {
    replay.final=malloc(bytes);if(!replay.final)goto fail;
    memcpy(replay.final,replay.scratch,bytes);replay.final_bytes=bytes;
    if(!RtlRollbackLoadFromMemory(replay.checkpoint,replay.checkpoint_bytes))goto fail;
    replay.phase=3;replay.index=0;
   }
  }else {
   ReplayDigest expected=replay.digests[replay.index];
   if((expected.all!=d.all||expected.bytes!=d.bytes)&&replay.first_bad<0) {
    replay.first_bad=replay.index+1;replay.expected=expected;replay.actual=d;
   }
   if(++replay.index==replay.n) {
    replay.final_equal=bytes==replay.final_bytes&&!memcmp(replay.final,replay.scratch,bytes);
    size_t max=bytes<replay.final_bytes?bytes:replay.final_bytes;
    for(replay.first_diff=0;replay.first_diff<max&&replay.final[replay.first_diff]==replay.scratch[replay.first_diff];replay.first_diff++);
    if(replay.first_bad<0){replay.expected=expected;replay.actual=d;}
    replay.phase=4;replay_release();return;
   }
  }
 }
 *inputs=replay.inputs;return;
fail:
 replay.phase=5;replay_release();
}
void ZeldaWorldSetup(void) {
 if(!command_mutex)command_mutex=SDL_CreateMutex();
 debug_server_set_game_command_handler(queued_command);
 previous_pc_hook=g_interp_bridge_pc_hook;g_interp_bridge_pc_hook=world_pc_hook;
 RtlSetStateExtraBound(world_state_bound);
}
