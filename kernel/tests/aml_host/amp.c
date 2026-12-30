// Prueba de kernel/acpi_crs.c: un amplificador I2C como los de los portatiles.
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "acpi_aml.h"
#include "acpi_crs.h"
static uint8_t *dsdt;
const uint8_t *acpi_get_dsdt(void){return dsdt;}
int acpi_get_ssdt_count(void){return 0;}
const uint8_t *acpi_get_ssdt(int i){return 0;}
struct task{int x;}; static struct task T;
struct task *sched_current(void){return &T;}
void sched_yield(void){}
unsigned long sched_get_ticks(void){return 0;}
void *mmio_map(uint64_t pa, uint64_t sz, uint64_t fl){return 0;}
unsigned long sched_stack_left(void){return 1<<20;}
uint8_t inb(uint16_t p){return 0;}
uint16_t inw(uint16_t p){return 0;}
uint32_t inl(uint16_t p){return 0;}
void outb(uint16_t p,uint8_t v){}
void outw(uint16_t p,uint16_t v){}
void outl(uint16_t p,uint32_t v){}
static int fails;
#define OK(c) do { if (!(c)) { printf("FALLO linea %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main(void){
  FILE *f=fopen("amp.aml","rb"); fseek(f,0,SEEK_END); long l=ftell(f); rewind(f);
  dsdt=malloc(l); fread(dsdt,1,l,f); OK(aml_init()==0);
  char p[96], s[32]; uint64_t v[8];
  OK(!acpi_dev_find("CSC3551",0,p,sizeof p) && !strcmp(p,"\\_SB_.SPKR"));
  OK(acpi_dev_find("CSC3551",1,s,sizeof s)); OK(acpi_dev_find("CSC3554",0,s,sizeof s));
  OK(!acpi_dev_string(p,"_SUB",s,sizeof s) && !strcmp(s,"17AA3847"));
  struct acpi_crs_item it[8]; memset(it,0,sizeof it);
  int n=acpi_dev_crs(p,it,8); OK(n==5);
  OK(it[0].type==ACPI_CRS_I2C && it[0].addr==0x40 && it[0].speed==1000000 && !strcmp(it[0].path,"\\_SB_.I2C1"));
  OK(it[1].type==ACPI_CRS_I2C && it[1].addr==0x41);
  OK(it[2].type==ACPI_CRS_GPIO && !it[2].gpio_int && it[2].pin==6 && it[2].gpio_no==0 && !strcmp(it[2].path,"\\_SB_.GPIO"));
  OK(it[3].type==ACPI_CRS_GPIO && it[3].gpio_int && it[3].edge && it[3].pin==8 && it[3].gpio_no==1);
  OK(it[4].type==ACPI_CRS_GPIO && it[4].pin==0x17 && it[4].gpio_no==2);
  OK(acpi_dev_prop(p,NULL,NULL,0)==1);
  OK(acpi_dev_prop(p,"cirrus,dev-index",v,8)==2 && v[0]==0x40 && v[1]==0x41);
  OK(acpi_dev_prop(p,"reset-gpios",v,8)==8 && v[0]==AML_DSD_REF && v[1]==0 && v[4]==AML_DSD_REF);
  OK(acpi_dev_prop(p,"cirrus,single",v,8)==1 && v[0]==0x5A);
  OK(acpi_dev_prop(p,"no-existe",v,8)==-1);
  static const uint8_t u[16]={0xdc,0x0c,0xd9,0x50,0xe4,0x3d,0x18,0x4f,0xb5,0x28,0xc7,0xfe,0x3b,0x71,0xf4,0x0d};
  OK(acpi_dev_dsm(p,u,0,0,v)==2 && v[0]==0x21); OK(acpi_dev_dsm(p,u,0,5,v)==1 && v[0]==1);
  OK(acpi_dev_dsm(p,(const uint8_t*)"0123456789abcdef",0,0,v)==2 && v[0]==0);
  OK(!acpi_dev_find("AMDI0010",0,p,sizeof p) && acpi_dev_crs(p,it,8)==2);
  OK(it[0].type==ACPI_CRS_MEM && it[0].addr==0xFEDC5000 && it[0].len==0x1000 && it[1].type==ACPI_CRS_IRQ && it[1].pin==14);
  OK(acpi_dev_ints(p,"FMCN",v,8)==3 && v[0]==0x64 && v[2]==0x1E && acpi_dev_ints(p,"SSCN",v,8)==-1);
  OK(acpi_dev_prop(p,NULL,NULL,0)==-1);
  OK(aml_resolve("\\_SB.SPKR","^GPIO",s,sizeof s)==0 && !strcmp(s,"\\_SB_.GPIO"));
  OK(aml_resolve("\\_SB.SPKR","GPIO",s,sizeof s)==0 && aml_resolve("\\_SB.SPKR","^GPI",s,sizeof s));
  uint8_t bad[]={0x8E,0xFF,0x00,1}; OK(acpi_crs_parse(bad,4,"\\",it,8)==-1);
  printf(fails?"amp: FALLOS=%d\n":"amp: TODO OK\n",fails);
  return fails;
}
