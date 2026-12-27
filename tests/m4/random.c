#define main paging_main
#include "../tcg/x86_64/system/paging.c"
#undef main
typedef struct { uint64_t g[16], rflags, rip, vector, error, cr2, rsp0; uint8_t pad[8]; uint8_t x[1024] __attribute__((aligned(64))); } State;
State st __attribute__((aligned(64)));
extern const char vec2[]; void run_state(uint64_t cs, uint64_t ss, uint64_t mask);
asm("run_state: push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15\n"
 "mov %rsp, st+168(%rip)\n push %rsi\n push st+32(%rip)\n push st+128(%rip)\n push %rdi\n push st+136(%rip)\n"
 "test %rdx,%rdx\n jz 1f\n mov %edx,%eax\n xor %edx,%edx\n xrstor st+192(%rip)\n jmp 2f\n 1: fxrstorq st+192(%rip)\n movq %rdx, %xmm15\n 2:\n"
 "mov st+0(%rip),%rax\n mov st+8(%rip),%rcx\n mov st+16(%rip),%rdx\n mov st+24(%rip),%rbx\n mov st+40(%rip),%rbp\n mov st+48(%rip),%rsi\n mov st+56(%rip),%rdi\n"
 "mov st+64(%rip),%r8\n mov st+72(%rip),%r9\n mov st+80(%rip),%r10\n mov st+88(%rip),%r11\n mov st+96(%rip),%r12\n mov st+104(%rip),%r13\n mov st+112(%rip),%r14\n mov st+120(%rip),%r15\n iretq\n"
 "exc2: cld\n mov %rax,st+0(%rip)\n mov %rcx,st+8(%rip)\n mov %rdx,st+16(%rip)\n mov %rbx,st+24(%rip)\n mov %rbp,st+40(%rip)\n mov %rsi,st+48(%rip)\n mov %rdi,st+56(%rip)\n"
 "mov %r8,st+64(%rip)\n mov %r9,st+72(%rip)\n mov %r10,st+80(%rip)\n mov %r11,st+88(%rip)\n mov %r12,st+96(%rip)\n mov %r13,st+104(%rip)\n mov %r14,st+112(%rip)\n mov %r15,st+120(%rip)\n"
 "pop st+144(%rip)\n pop st+152(%rip)\n pop st+136(%rip)\n pop %rax\n pop st+128(%rip)\n pop st+32(%rip)\n mov %cr2,%rax\n mov %rax,st+160(%rip)\n"
 "mov usemask(%rip),%eax\n test %eax,%eax\n jz 1f\n xor %edx,%edx\n xsave st+192(%rip)\n jmp 2f\n 1: fxsaveq st+192(%rip)\n 2:\n"
 "mov st+168(%rip),%rsp\n pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx\n ret\n"
 ".balign 16\nvec2:\n i=0\n .rept 256\n .balign 16\n .if i != 8 && (i < 10 || i > 14) && i != 17\n push $0\n .endif\n push $i\n jmp exc2\n i=i+1\n .endr\n");
uint32_t usemask;
static int classes;
static uint64_t rs; static uint32_t rnd(void){ rs ^= rs<<13; rs ^= rs>>7; rs ^= rs<<17; return (rs*0x9e3779b97f4a7c15ULL)>>32; }
/* half of them: runs of ones, small ones, multiples of 4096 */
static uint32_t immz(void){ uint32_t a=rnd(), v; switch(a&7){ case 0: v=((2u<<(a>>3&31))-1); v=v<<(a>>8&31); return a&0x10000?~v:v; case 1: return a>>20; case 2: return -(a>>20); case 3: return (a>>20)<<12; default: return rnd(); } }
static uint32_t R(uint32_t n){ return rnd()%n; }
static uint8_t *p, *start;
#define CODE (USER+5*4096)
#define DATA (USER+16*4096)
static int hasavx;
enum { UNDEF=1, IMM8=2, IMMZ=4, MEM=8, REG=16, NOM=32 };
/* one-byte map */
static int c32; static int one(uint8_t *f){ for(;;){ int o=R(256); if(!c32&&o>=0x40&&o<=0x4f) continue; 
  switch(o){ case 0x26: case 0x2e: case 0x36: case 0x3e: case 0x64: case 0x65: case 0x66: case 0x67: case 0x0f: case 0xf0: case 0xf2: case 0xf3: continue;
  case 0x70 ... 0x7f: case 0x9a: case 0xc2: case 0xc3: case 0xc4: case 0xc5: case 0xca ... 0xcf: case 0xe0 ... 0xeb: case 0xf4: case 0xfa: case 0xfb: case 0x8e: case 0x6c ... 0x6f: case 0xec ... 0xef: case 0x9b: case 0xf1: continue;
  case 0xd8 ... 0xdf: continue; }
  *f=0; if ((o<0x40 && (o&7)<4)|| o==0x63 || (o>=0x84&&o<=0x8b)|| o==0x8d) *f=NOM^NOM; else if(o<0x40){ *f=NOM|((o&7)==4?IMM8:(o&7)==5?IMMZ:0);} else if (o==0x69) *f=IMMZ|UNDEF; else if (o==0x6b) *f=IMM8|UNDEF; else if (o==0x80||o==0x82||o==0x83||o==0xc6) *f=IMM8; else if (o==0x81||o==0xc7) *f=IMMZ; else if (o==0xc0||o==0xc1) *f=IMM8|UNDEF; else if (o>=0xd0&&o<=0xd3) *f=UNDEF; else if (o==0x8f||o==0xfe||o==0xff||o==0x8c) *f=0; else if (o==0xf6||o==0xf7) *f=UNDEF; else if (o==0x68) *f=NOM|IMMZ; else if (o==0x6a) *f=NOM|IMM8; else if (o==0xa8) *f=NOM|IMM8; else if (o==0xa9) *f=NOM|IMMZ; else if (o>=0xb0&&o<=0xb7) *f=NOM|IMM8; else if (o==0xc8) continue; else if (o>=0xb8&&o<=0xbf) *f=64|NOM; else if (o>=0xa0&&o<=0xa3) continue; else *f=NOM; return o; } }
static int denied0f(int o){ switch(o){ case 0x05: case 0x07: case 0x34: case 0x35: case 0x31: case 0x33: case 0xa2: case 0x01: case 0xae: case 0xc7: case 0x38: case 0x3a: case 0x80 ... 0x8f: case 0xff: case 0x0b: case 0xb9: case 0xa1: case 0xa9: case 0xb2: case 0xb4: case 0xb5: case 0x00: case 0x0f: case 0x1a: case 0x1b: case 0x20 ... 0x23: case 0x30: case 0x32: case 0x08: case 0x09: case 0x06: case 0x02: case 0x03: case 0x0e: return 1; } return 0; }
static int imm0f(int o){ return (o>=0x70&&o<=0x73)||o==0xc2||(o>=0xc4&&o<=0xc6)||o==0xa4||o==0xac||o==0xba; }
static int undef0f(int o){ return o==0xa3||o==0xab||o==0xb3||o==0xbb||o==0xba||o==0xa4||o==0xa5||o==0xac||o==0xad||o==0xaf||o==0xbc||o==0xbd; }
static void modrm(int mem, int rex, int vsib){ /* mem: percent */
  int reg=R(8); if (reg==4 && R(8)) reg=0; if (reg==7&&R(4)) reg=1;
  if ((!vsib && (int)R(100)>=mem)||classes==8){ int rm=R(8); if (rm==4&&R(8)) rm=2; *p++=0xc0|reg<<3|rm; return; }
  int m=R(8); if (vsib) { *p++=0x44|reg<<3; *p++=R(4)<<6|R(8)<<3|7; *p++=R(64); return; }
  if (m<4){ *p++=0x40|reg<<3|7; *p++=R(256);} else if(m<6){ *p++=0x80|reg<<3|7; *(int32_t*)p=(int)R(1024)-512; p+=4; } else if (m==6){ *p++=0x44|reg<<3; *p++=R(4)<<6|4<<3|7; *p++=R(256);} else { *p++=0x44|reg<<3; *p++=R(4)<<6|1<<3|7; *p++=R(256);} }
static int nrex;
static void insn(void){ int k=R(100), pfx=0, rex=0, undef=0; nrex=0;
  int px=R(8); if (px==0) pfx=0x66; else if (px==1) pfx=0xf3; else if (px==2) pfx=0xf2;
  if (R(2)&&!c32) rex=0x40|R(16)&~(R(8)?1:0); 
  int cl=classes==8?(k<40?2:k<55?3:4):classes; if (!cl) cl = k<30?1:k<55?2:k<70?3:(k<95&&hasavx)?4:5;
  if (cl==1){ uint8_t f; int o=one(&f); if(pfx) *p++=pfx; else if(!R(20)) *p++=0xf0; if(!R(30)) *p++=0x64+R(2); if(!R(20)) *p++=0x67; if(rex)*p++=rex; *p++=o; undef=f&UNDEF; uint8_t *mp=p; if(!(f&NOM)) modrm(50,rex,0); if ((o==0xff||o==0xfe)&&((*mp>>3&7)>1)) *mp&=~0x30; if(o==0xf6||o==0xf7){ if((*mp>>3&7)<2){ if(o==0xf6||0)*p++=rnd(); else { int n=(!(rex&8)&&pfx==0x66)?2:4; uint32_t v=immz(); while(n--){*p++=v;v>>=8;} } } }
    if(f&IMM8)*p++=rnd(); if(f&IMMZ){int n=(!(rex&8)&&pfx==0x66)?2:4; uint32_t v=immz(); while(n--){*p++=v;v>>=8;}} if(f&64){int n=(rex&8)?8:pfx==0x66?2:4; while(n--)*p++=rnd();}
  } else if (cl==2){ int o; do o=R(256); while(denied0f(o)); if(pfx)*p++=pfx; if(((o==0xbc||o==0xbd)&&!pfx)||o==0xbd||o==0xbc)rex|=0x48; if(o>=0xc8&&o<=0xcf&&pfx==0x66)rex|=0x48; if(rex)*p++=rex; *p++=0x0f; *p++=o; undef=undef0f(o); if(!(o==0x77||(o>=0xc8&&o<=0xcf)||o==0xa0||o==0xa8||o==0x0e)) modrm((o==0xe7||o==0x12||o==0x13||o==0x16||o==0x17||o==0x2b)&&pfx?100:o==0xe7?100:((o==0x2a||o==0x2c||o==0x2d||(o>=0xd1&&o<=0xd3))||o==0xe1||o==0xe2||(o>=0xf1&&o<=0xf3))&&pfx==0x66?0:50,rex,0); if(imm0f(o))*p++=rnd();
  } else if (cl==3){ int three=R(3)==0, o=R(256); if(pfx!=0x66&&R(4))pfx=0x66; if(!three&&o>=0x80&&o<=0x82) o=0; if(pfx)*p++=pfx; if(rex)*p++=rex; *p++=0x0f; *p++=three?0x3a:0x38; if(R(4)) { static const uint8_t g38[]={0,1,2,3,4,5,6,7,8,9,10,11,0x10,0x14,0x15,0x17,0x1c,0x1d,0x1e,0x20,0x21,0x22,0x23,0x24,0x25,0x28,0x29,0x2a,0x2b,0x30,0x31,0x32,0x33,0x34,0x35,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,0x40,0x41,0xdb,0xdc,0xdd,0xde,0xdf,0xf0,0xf1}, g3a[]={8,9,10,11,12,13,14,15,0x14,0x15,0x16,0x17,0x20,0x21,0x22,0x40,0x41,0x42,0x44,0x60,0x61,0x62,0x63,0xdf}; o=three?g3a[R(sizeof g3a)]:g38[R(sizeof g38)]; } *p++=o; if(three&&(o==0x60||o==0x61)&&rex) p[-4]&=~8; modrm(50,rex,0); if(three)*p++=rnd();
  } else if (cl==4){ int map=1+R(3), o, vs=0; do o=R(256); while((map==1&&o==0xae)); if(map!=1&&R(4)==0) o=0x90+R(48); vs=map==2&&o>=0x90&&o<=0x93&&R(8); int pp=map>1&&R(6)?1:R(4); if (R(3)==0&&map==2) { o=0xf2+R(6); pp=R(4); undef=1; }
     uint8_t *q=p; *p++=0xc4; *p++=(R(2)<<7)|(R(2)<<6)|(R(6)?0x20:0)|map; *p++=(R(2)<<7)|((R(3)?R(16):15)<<3)|((R(2))<<2)|pp; *p++=o; if(!(map==1&&o==0x77)) modrm(50,0,vs); if(map==3||(map==1&&(imm0f(o)&&o!=0xba)))*p++=rnd(); if(map==1&&(o==0x2e||o==0x2f))undef=0;
  } else { int o=0xd8+R(8), nof=R(20); if (pfx&&R(4)==0)*p++=pfx; uint8_t *q=p+1; *p++=o; modrm(50,0,0); if(o==0xd9&&*q>=0xf0&&nof) *q=0xc8|(*q&7); if((*q>>6)!=3 && (o==0xd9||o==0xdd) && ((*q>>3&7)==4||(*q>>3&7)==6)) *q&=~0x30; }
  if (undef){ *p++=0x39; *p++=0xc0; } }
static int c32;
static void run_one(uint64_t n, int print, uint64_t seed){
  uint8_t *code=kernel(data[5]), *mem=kernel(data[7]); static uint8_t init[4096];
  rs=(n+1)*0x9e3779b97f4a7c15ULL^seed; for(int i=0;i<8;i++) rnd();
  start=p=code; int cnt=classes==8?1:1+R(3);
  if(classes==6){ int o=n&255,map=(n>>8&3)+1,pp=n>>10&3,vl=n>>12&1,vw=n>>13&1,v=n>>14&1,m=n>>15&1,r=n>>16&7; if(map==4){map=1;}
    *p++=0xc4; *p++=0xe0|map; *p++=vw<<7|(v?0xa:0xf)<<3|vl<<2|pp; *p++=o; if(!(map==1&&o==0x77)){ if(m){*p++=0x47|r<<3; *p++=0x20;} else *p++=0xc1|r<<3; } *p++=0x90;*p++=0x90;*p++=0x90;*p++=0x90; }
  else for(int i=0;i<cnt;i++) insn(); for(int i=0;i<16;i+=2){*p++=0xcd;*p++=0x80;}
  static const uint64_t sp[]={0,1,-1ull,0x7f,0x80,0xff,0x7fff,0x8000,0x7fffffff,0x80000000,0xffffffff,0x8000000000000000,0x7fffffffffffffff,32,64,2};
  static const uint32_t fl[]={0,0x80000000,0x3f800000,0xbf800000,0x7f800000,0xff800000,0x7fc00000,0x7fa00000,0x00000001,0x007fffff,0x7f7fffff,0x4b000000,0x4f000000,0xcf000000,0x3f000000,0x5f000000};
  static const uint64_t dl[]={0,0x8000000000000000,0x3ff0000000000000,0xbff0000000000000,0x7ff0000000000000,0xfff8000000000000,0x7ff4000000000000,1,0x000fffffffffffff,0x7fefffffffffffff,0x4330000000000000,0x41e0000000000000,0x43e0000000000000,0xc3e0000000000000,0x3fe0000000000000,0x36a0000000000000};
  for(int i=0;i<4096;i+=8){ uint64_t v; int k=R(5); v=k==0?sp[R(16)]:k==1?fl[R(16)]|(uint64_t)fl[R(16)]<<32:k==2?dl[R(16)]:k==3?((uint64_t)(0x3f000000+R(0x2000000))<<32|(0x3f000000+R(0x2000000))):(uint64_t)rnd()<<32|rnd(); *(uint64_t*)(init+i)=v; }
  for(int i=0;i<4096;i++) mem[i]=init[i];
  for(int i=0;i<1024;i++) st.x[i]=0;
  *(uint16_t*)(st.x+0)=0x37f; *(uint32_t*)(st.x+24)= R(4)? 0x1f80 : 0x1f80|(R(4)<<13)|(R(2)<<15)|(R(2)<<6);
  for(int i=0;i<16*2;i++){ ((uint64_t*)(st.x+160))[i]=((uint64_t*)init)[R(500)]; if(hasavx)((uint64_t*)(st.x+576))[i]=((uint64_t*)init)[R(500)]; }
  if(hasavx) *(uint64_t*)(st.x+512)=7;
  if(classes==5||R(4)==0){ /* x87 stack */ int nn=classes==5?5+R(3):R(9); st.x[4]=0; int top=(8-nn)&7; st.x[3]=top<<3; for(int i=0;i<nn;i++){ st.x[4]|=1<<((top+i)&7); uint64_t m=((uint64_t)rnd()<<32|rnd())|1ull<<63; int e=R(4)?0x3ff0+R(32):R(3)?R(2)*0x7fff:0x3ff0+R(80); if(e==0&&R(2)) m&=~(1ull<<63); if(!R(6)) m=1ull<<63; *(uint64_t*)(st.x+32+16*i)=m; *(uint16_t*)(st.x+40+16*i)=e|R(2)<<15; } }
  for(int i=0;i<16;i++) st.g[i]=R(2)?sp[R(16)]:((uint64_t)rnd()<<32|rnd());
  st.g[7]=DATA+1024+(R(2)?R(1024):R(64)*16); if(R(2)) st.g[6]=DATA+R(2048); st.g[4]=DATA+2048+R(128)*8; if(R(2)) st.g[1]=R(64); st.g[4]&=~15ull;
  st.rflags=2|(rnd()&0x8d5); if(R(8)==0) st.rflags|=0x400; st.rip=CODE; if(classes==6){ st.g[7]=DATA+1024; *(uint32_t*)(st.x+24)=0x1f80; }
  if(c32){ for(int i=0;i<16;i++) if(i!=4&&i!=7&&!(i==6&&st.g[6]>>32==0x80)) st.g[i]=(uint32_t)st.g[i]; st.g[7]=0xc0000000|(uint32_t)st.g[7]; st.g[4]=0xc0000000|(uint32_t)st.g[4]; if(st.g[6]>>32) st.g[6]=0xc0000000|(uint32_t)st.g[6]; st.rip=0xc0000000|(uint32_t)CODE; for(int i=8;i<16;i++) st.g[i]=0; }
  State in=st; run_state(c32?0x3b:USER_CS,USER_SS,hasavx?7:0); if(c32) for(int i=8;i<16;i++) st.g[i]=0;
  if(st.vector==12) st.vector=13;
  if(classes<5){ for(int k=0;k<2;k++) for(int i=0;i<64;i++){ uint32_t*q=(uint32_t*)(st.x+(k?576:160))+i; if((*q&0x7fc00000)==0x7fc00000) *q=0x7fc00000; if((i&1)&&(*q&0x7ff80000)==0x7ff80000){*q=0x7ff80000;q[-1]=0;} } }
  int sf=0; if(classes==5){ sf=st.x[2]&0x40; st.x[3]&=~2; }
  uint32_t h8=0; if(classes==8){ st.vector=st.vector==128?128:0; uint64_t g=0xcbf29ce484222325ULL; for(int i=0;i<16;i++) if(i!=4) g=(g^st.g[i])*0x100000001b3ULL,g^=g>>29; for(int i=0;i<32;i++) g=(g^((uint64_t*)(st.x+160))[i])*0x100000001b3ULL,g^=g>>29; for(int i=0;i<32;i++) g=(g^((uint64_t*)(st.x+576))[i])*0x100000001b3ULL,g^=g>>29; g=(g^(*(uint32_t*)(st.x+24)&0xffff))*0x100000001b3ULL; g^=g>>29; g=(g^(st.rflags&0x8c5))*0x100000001b3ULL; g^=g>>29; h8=g; }
  uint64_t h=0xcbf29ce484222325ULL;
#define H(v) h=(h^(v))*0x100000001b3ULL, h^=h>>29
  for(int i=0;i<16;i++) H(st.g[i]); H(st.rflags); H(st.rip); H(st.vector); H(st.error); if(st.vector==14) H(st.cr2);
  /* no FIP, FDP, FOP */
  *(uint32_t*)(st.x+24)&=~2; if(classes!=5) for(int i=0;i<8;i++) *(uint16_t*)(st.x+40+16*i)=0; if(classes!=5&&st.vector!=128) for(int i=0;i<160;i++) if(i<24||i>31) st.x[i]=0;
  if(classes==5){ *(uint16_t*)st.x=(*(uint16_t*)st.x&0x1f3f)|0x40; }
  *(uint16_t*)(st.x+6)=0; for(int i=8;i<24;i++) st.x[i]=0; *(uint64_t*)(st.x+512)=0;
  for(int i=0;i<104;i++) if (i!=0 || 1) H(((uint64_t*)st.x)[i]); 
  for(int i=0;i<512;i++) H(((uint64_t*)mem)[i]);
  if(classes==8&&!print){ ml_printf("%x %d %x\n",(uint32_t)h,(int)st.vector,h8); return; }
  if(classes==5&&!print){ ml_printf(sf?"SF\n":"%x\n",(uint32_t)h); return; }
  if(classes==6&&!print){ ml_printf("%x %d\n",(uint32_t)h,st.vector==128?0:(int)st.vector); return; }
  if(!print) { ml_printf("%x\n",(uint32_t)h); return; }
  ml_printf("test %d code:", (int)n); for(uint8_t*q=start;q<p-14;q++) ml_printf(" %x",*q); ml_printf("\n");
  ml_printf("vector %d error 0x%lx rip +0x%lx flags 0x%lx->0x%lx mxcsr 0x%x->0x%x cr2 0x%lx\n",(int)st.vector,st.error,st.rip-CODE,in.rflags,st.rflags,*(uint32_t*)(in.x+24),*(uint32_t*)(st.x+24),st.vector==14?st.cr2:0);
  static const char *const nm[]={"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi","r8","r9","r10","r11","r12","r13","r14","r15"};
  for(int i=0;i<16;i++) ml_printf(" %s 0x%lx->0x%lx\n",nm[i],in.g[i],st.g[i]);
  ml_printf(" x87 0x%lx->0x%lx\n",*(uint64_t*)in.x,*(uint64_t*)st.x);
  for(int i=0;i<8;i++) if(((uint64_t*)(st.x+32+16*i))[0]||((uint64_t*)(in.x+32+16*i))[0]) ml_printf(" st%d 0x%lx:0x%lx->0x%lx:0x%lx\n",i,((uint64_t*)(in.x+40+16*i))[0]&0xffff,((uint64_t*)(in.x+32+16*i))[0],((uint64_t*)(st.x+40+16*i))[0],((uint64_t*)(st.x+32+16*i))[0]);
  for(int i=0;i<16;i++){ uint64_t*a=(uint64_t*)(in.x+160+16*i),*b=(uint64_t*)(st.x+160+16*i),*c=(uint64_t*)(in.x+576+16*i),*d=(uint64_t*)(st.x+576+16*i); ml_printf(" v%d 0x%lx:0x%lx:0x%lx:0x%lx->0x%lx:0x%lx:0x%lx:0x%lx\n",i,c[1],c[0],a[1],a[0],d[1],d[0],b[1],b[0]); }
  for(int i=0;i<4096;i+=8) if(*(uint64_t*)(mem+i)!=*(uint64_t*)(init+i)) ml_printf(" mem+0x%x 0x%lx->0x%lx\n",i,*(uint64_t*)(init+i),*(uint64_t*)(mem+i));
}
int main(void){ uint32_t b,c; uint64_t *par;
  setup(); for(int i=0;i<256;i++){ uint64_t e=KERNEL+phys(vec2)+16*i; idt[i].offset0=e; idt[i].offset1=e>>16; idt[i].offset2=e>>32; } 
  asm volatile("lea 1f(%%rip), %%rax\n add %0, %%rax\n add %0, %%rsp\n jmp *%%rax\n 1:" :: "r" (KERNEL) : "rax", "memory");
  cpuid(1,&b,&c); if (c>>26&1){ write_cr4(read_cr4()|1<<18|1<<10); hasavx=(c>>28&1); asm volatile("xsetbv"::"c"(0),"a"(hasavx?7:3),"d"(0)); usemask=hasavx?7:3; if(!hasavx)usemask=0; } write_cr4(read_cr4()|1<<10);
  map(0,5,phys(data[5])|P|U); map(0,16,phys(data[7])|P|W|U|NX);
  par=(uint64_t*)(KERNEL+0x3000000); uint64_t from=par[0],to=par[1],seed=par[2]; classes=par[3]&15; c32=par[3]>>4; { gdt[7]=0x00cffb000000ffff; struct { uint16_t l; uint64_t b; } __attribute__((packed)) r={63,KERNEL+phys(gdt)}; asm volatile("lgdt %0"::"m"(r)); static Table plow; uint64_t*t=kernel(plow); for(int i=0;i<512;i++) t[i]=((uint64_t*)kernel(pdpt_kernel))[i]; t[3]=phys(pd[0])|P|W|U; ((uint64_t*)kernel(pml4[0]))[0]=phys(plow)|P|W|U; write_cr3(phys(pml4[0])); if(c32) asm volatile("mov %0,%%ds; mov %0,%%es"::"r"(0x1b)); }
  if(to==from+1) run_one(from,1,seed); else for(uint64_t n=from;n<to;n++) run_one(n,0,seed);
  asm volatile("lea 1f(%%rip), %%rax\n sub %0, %%rax\n sub %0, %%rsp\n jmp *%%rax\n 1:" :: "r" (KERNEL) : "rax", "memory");
  return 0; }
