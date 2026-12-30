#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "acpi_aml.h"
static uint8_t *dsdt;
const uint8_t *acpi_get_dsdt(void){return dsdt;}
int acpi_get_ssdt_count(void){return 0;}
const uint8_t *acpi_get_ssdt(int i){return 0;}
struct task{int x;}; static struct task T;
struct task *sched_current(void){return &T;}
void sched_yield(void){}
static uint8_t mem[0x2000];
void *mmio_map(uint64_t pa, uint64_t sz, uint64_t fl){ printf("mmio_map %lx %lx\n",pa,sz); return mem + (pa - 0x7F001000ULL) + 0x1000 - 0x1000; }
uint8_t ec[256]; int ecst=0, ecaddr=0; uint8_t obf=0, outv=0; int nrd=0, nwr=0;
uint8_t io[16];
uint8_t inb(uint16_t p){
  if(p==0x66) return obf?1:0;
  if(p==0x62){ obf=0; return outv; }
  if(p>=0x1800&&p<0x1810) return io[p-0x1800];
  return 0; }
void outb(uint16_t p,uint8_t v){
  if(p==0x66){ ecst = v==0x80?1: v==0x81?3:0; return;}
  if(p==0x62){
    if(ecst==1){ outv=ec[v]; obf=1; ecst=0; nrd++; }
    else if(ecst==3){ ecaddr=v; ecst=4; }
    else if(ecst==4){ ec[ecaddr]=v; ecst=0; nwr++; }
    return; }
  if(p>=0x1800&&p<0x1810) io[p-0x1800]=v; }
uint16_t inw(uint16_t p){return inb(p)|inb(p+1)<<8;}
uint32_t inl(uint16_t p){return inw(p)|(uint32_t)inw(p+2)<<16;}
void outw(uint16_t p,uint16_t v){outb(p,v);outb(p+1,v>>8);}
void outl(uint16_t p,uint32_t v){outw(p,v);outw(p+2,v>>16);}
uint64_t sched_get_ticks(void){static uint64_t t;return t++;}
size_t sched_stack_left(void){return 1<<20;}
static char nt_path[96]; static uint32_t nt_val; static int nt_n;
static void on_nt(const char*p,uint32_t v){snprintf(nt_path,sizeof nt_path,"%s",p);nt_val=v;nt_n++;}
int main(){
  FILE*f=fopen("dsdt.aml","rb"); dsdt=malloc(65536); fread(dsdt,1,65536,f);
  ec[0x38]=0x02|0x20; // estado 2, cargando
  ec[0xA0]=0x10; ec[0xA1]=0x27; // 10000 restante
  ec[0xA2]=0x20; ec[0xA3]=0x4E; // 20000 última carga
  ec[0xA4]=0x30; ec[0xA5]=0x75; // diseño 30000
  ec[0xA6]=0x40; ec[0xA7]=0x2E; // 11840 mV
  mem[0]=0x11; mem[1]=0x22; mem[2]=7;
  if(aml_init()){printf("init fail\n");return 1;}
  char p[128]; int fails=0;
  if(aml_find_battery(p,sizeof p)){printf("no bat\n");return 1;}
  printf("bat=%s\n",p);
  for(int it=0;it<3;it++){
  aml_scratch_begin();
  char q[140]; snprintf(q,sizeof q,"%s._BIF",p);
  aml_object_t **e; uint32_t n;
  if(aml_get_package(q,&e,&n)){printf("BIF fail\n");return 1;}
  printf("BIF n=%u dc=%lu fc=%lu warn=%lu model=%s\n",n,aml_to_integer(e[1]),aml_to_integer(e[2]),aml_to_integer(e[5]),aml_to_string(e[9]));
  fails += aml_to_integer(e[1])!=30000 || aml_to_integer(e[2])!=20000 || aml_to_integer(e[5])!=2000;
  snprintf(q,sizeof q,"%s._BST",p);
  if(aml_get_package(q,&e,&n)){printf("BST fail\n");return 1;}
  printf("BST n=%u st=%lu rate=%lu rem=%lu volt=%lu\n",n,aml_to_integer(e[0]),aml_to_integer(e[1]),aml_to_integer(e[2]),aml_to_integer(e[3]));
  fails += aml_to_integer(e[0])!=2 || aml_to_integer(e[2])!=10000 || aml_to_integer(e[1])!=10000 || aml_to_integer(e[3])!=11840;
  aml_scratch_end();
  }
  // Teclas Fn: _Qxx -> Notify sobre la pantalla y sobre el dispositivo de Toshiba.
  aml_set_notify_handler(on_nt);
  aml_scratch_begin();
  aml_eval("\\_SB_.PCI0.LPCB.EC0_._Q11");
  printf("Q11: n=%d %s 0x%x\n",nt_n,nt_path,nt_val); fails+=nt_n!=1||strcmp(nt_path,"\\_SB_.PCI0.GFX0.LCD0")||nt_val!=0x86;
  aml_eval("\\_SB_.PCI0.LPCB.EC0_._Q12");
  printf("Q12: n=%d %s 0x%x\n",nt_n,nt_path,nt_val); fails+=nt_n!=2||strcmp(nt_path,"\\_SB_.VALZ")||nt_val!=0x80;
  char tp[96]; int fr=aml_find_hid("TOS6208",tp,sizeof tp); printf("TOS6208: %d %s\n",fr,tp); fails+=fr||strcmp(tp,"\\_SB_.VALZ")||!aml_find_hid("TOS1900",tp,sizeof tp);
  uint64_t in[6]={0xff00,0x2a,3<<13,0,0,0};
  aml_object_t *h=aml_eval_int_args("\\_SB_.VALZ.GHCI",in,6); fails+=aml_package_count(h)!=6||aml_to_integer(h->package.elems[0]);
  aml_scratch_end(); aml_scratch_begin(); // el nivel guardado sobrevive al arena
  in[0]=0xfe00; in[2]=0; h=aml_eval_int_args("\\_SB_.VALZ.GHCI",in,6);
  printf("HCI brillo: %lu (esperado 3)\n",aml_to_integer(h->package.elems[2])>>13); fails+=aml_to_integer(h->package.elems[2])>>13!=3;
  in[1]=0x99; h=aml_eval_int_args("\\_SB_.VALZ.GHCI",in,6); fails+=aml_to_integer(h->package.elems[0])!=0x8000;
  aml_scratch_end();
  static const uint8_t g[16]={0,0x24,0x14,0x59,0xA3,0xC6,0xFA,0x40,0xBA,0xDB,0x8A,0x26,0x52,0x83,0x41,0}; fails+=!aml_wmi_has_guid(g);
  uint64_t cnt=0; aml_get_integer("\\_SB_.PCI0.LPCB.EC0_.CNT_",&cnt); printf("CNT=%lu\n",cnt); fails+=cnt!=3;
  aml_object_t *r=aml_eval("\\TWRT"); printf("TWRT=%lu (esperado 14)\n", aml_to_integer(r)); fails+=aml_to_integer(r)!=14;
  printf("ec40=%x ec41=%x osys=%02x%02x bnum=%x bflg-byte=%x qw=%02x..%02x io4=%x pdw=%02x%02x%02x%02x\n",ec[0x40],ec[0x41],mem[1],mem[0],mem[2],mem[3],mem[8],mem[15],io[4],io[11],io[10],io[9],io[8]);
  fails += ec[0x40]!=0x5A || ec[0x41]!=1 || mem[0]!=0x34 || mem[1]!=0x12 || mem[2]!=7 || mem[3]!=0xC0 || mem[8]!=8 || mem[15]!=1 || io[4]!=0x18 || io[8]!=0xBE || io[11]!=0xCA;
  r=aml_eval("\\TRD_"); printf("TRD=%lx\n",aml_to_integer(r)); fails+=aml_to_integer(r)!=0x1234+7;
  printf("EC lecturas=%d escrituras=%d\n",nrd,nwr);
  printf(fails?"FALLOS=%d\n":"TODO OK\n",fails);
  return fails;
}
