// SPDX-License-Identifier: GPL-2.0
/* Experimental MT6589/MT6320 VUL capture. Loading does not enable a microphone.
 * Stock B8000 A442 HAL: AnalogOpen ADC at 0x518f4/0x536e8; I2S at 0x55400.
 * A separate card leaves the built-in playback driver intact. Probe only while
 * the internal playback PCM is closed: both paths share PMIC audio power.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <sound/core.h>
#include <sound/pcm.h>

#define NAME "b8k-mic-probe"
#define BYTES 16384
#define DAC0 0x10
#define DAC1 0x14
#define CONN3 0x2c
#define I2S2 0x38
#define VUL_BASE 0x80
#define VUL_END 0x88
#define VUL_CUR 0x8c

struct mic {
 struct device *dev;
 struct snd_card *card;
 struct snd_pcm_substream *sub;
 struct regmap *pmic;
 void __iomem *afe, *infra;
 struct hrtimer timer;
 bool running, prepared, infra_off;
 u32 last_period, ticks, afe_saved[7];
 unsigned int pmic_saved[18];
};
static struct platform_device *pdev;
/* No SET/CLR aliases in the saved list: restore actual state registers. */
static const u16 pmic_regs[] = {0x102,0x128,0x712,0x4000,0x400e,0x4010,0x4020,
 0x4026,0x718,0x714,0x71a,0x71c,0x71e,0x744,0x746,0x72c,0x736};
static const u16 afe_regs[] = {0x0,DAC0,DAC1,CONN3,I2S2,VUL_BASE,VUL_END};
static void update(struct mic *m, u32 r, u32 val, u32 mask)
{ writel((readl(m->afe+r)&~mask)|(val&mask),m->afe+r); }

static void restore(struct mic *m)
{
 int i;
 if (!m->prepared) return;
 dev_info(m->dev,"stop: ticks=%u VUL_CUR=%08x DAC0=%08x\n",m->ticks,readl(m->afe+VUL_CUR),readl(m->afe+DAC0));
 WRITE_ONCE(m->running,false);
 update(m,DAC0,0,BIT(3));
 hrtimer_cancel(&m->timer);
 /* Do not restore shared clocks/power over a newly started playback stream. */
 if (readl(m->afe+DAC0)&(BIT(1)|BIT(2))) {
  /* UL SRC and ADC are capture-only. Always stop them even when shared
   * playback power must be left intact; never leave the microphone running. */
  regmap_write(m->pmic,0x71e,m->pmic_saved[12]);
  regmap_write(m->pmic,0x4010,m->pmic_saved[5]);
  writel(m->afe_saved[4],m->afe+I2S2);
  update(m,CONN3,m->afe_saved[3],BIT(0)|BIT(3));
  update(m,DAC1,m->afe_saved[2],(0xf<<16)|BIT(27)|BIT(28));
  dev_warn(m->dev,"playback started during capture; ADC/UL stopped, shared power left intact\n");
  m->prepared=false;
  return;
 }
 for(i=ARRAY_SIZE(pmic_regs)-1;i>=0;i--) regmap_write(m->pmic,pmic_regs[i],m->pmic_saved[i]);
 for(i=ARRAY_SIZE(afe_regs)-1;i>=0;i--) writel(m->afe_saved[i],m->afe+afe_regs[i]);
 if(m->infra_off) writel(BIT(5),m->infra+0x40);
 m->prepared=false;
}

static const struct snd_pcm_hardware hw = {
 .info=SNDRV_PCM_INFO_INTERLEAVED|SNDRV_PCM_INFO_MMAP|SNDRV_PCM_INFO_MMAP_VALID,
 .formats=SNDRV_PCM_FMTBIT_S16_LE,.rates=SNDRV_PCM_RATE_16000,
 .rate_min=16000,.rate_max=16000,.channels_min=2,.channels_max=2,
 .buffer_bytes_max=BYTES,.period_bytes_min=256,.period_bytes_max=4096,
 .periods_min=2,.periods_max=64,
};
static enum hrtimer_restart tick(struct hrtimer *timer)
{
 struct mic *m=container_of(timer,struct mic,timer);
 struct snd_pcm_substream *s=READ_ONCE(m->sub);
 u32 base,cur,off,period;
 if(!READ_ONCE(m->running)||!s) return HRTIMER_NORESTART;
 base=lower_32_bits(s->runtime->dma_addr); cur=readl(m->afe+VUL_CUR);
 if(m->ticks++==0)dev_info(m->dev,"first tick: base=%08x cur=%08x top=%08x dac=%08x i2s=%08x\n",base,cur,readl(m->afe),readl(m->afe+DAC0),readl(m->afe+I2S2));
 off=(cur>=base&&cur<base+snd_pcm_lib_buffer_bytes(s))?cur-base:0;
 period=off/snd_pcm_lib_period_bytes(s);
 if(period!=m->last_period){m->last_period=period;snd_pcm_period_elapsed(s);}
 hrtimer_forward_now(timer,ms_to_ktime(2));
 return READ_ONCE(m->running)?HRTIMER_RESTART:HRTIMER_NORESTART;
}
static int open_pcm(struct snd_pcm_substream *s)
{
 struct mic *m=snd_pcm_substream_chip(s);
 if(readl(m->afe+DAC0)&0xfe) return -EBUSY;
 s->runtime->hw=hw; m->sub=s; return 0;
}
static int close_pcm(struct snd_pcm_substream *s)
{struct mic *m=snd_pcm_substream_chip(s);restore(m);m->sub=NULL;return 0;}
static int params(struct snd_pcm_substream *s,struct snd_pcm_hw_params *p)
{return snd_pcm_lib_malloc_pages(s,params_buffer_bytes(p));}
static int free_pcm(struct snd_pcm_substream *s)
{restore(snd_pcm_substream_chip(s));return snd_pcm_lib_free_pages(s);}
static int prepare(struct snd_pcm_substream *s)
{
 struct mic *m=snd_pcm_substream_chip(s); int i,ret;
 restore(m);
 if(readl(m->afe+DAC0)&0xfe) return -EBUSY;
 for(i=0;i<ARRAY_SIZE(pmic_regs);i++) {
  ret=regmap_read(m->pmic,pmic_regs[i],&m->pmic_saved[i]); if(ret) return ret;
 }
 for(i=0;i<ARRAY_SIZE(afe_regs);i++)m->afe_saved[i]=readl(m->afe+afe_regs[i]);
 m->infra_off=!!(readl(m->infra+0x48)&BIT(5)); m->prepared=true;
 writel(BIT(5),m->infra+0x44);
 update(m,0x0,BIT(14),BIT(14)|BIT(2)|BIT(5)|BIT(6));
#define PMIC_WRITE(r,v) do{ret=regmap_write(m->pmic,r,v);if(ret)goto fail;}while(0)
#define PMIC_CHANGE(r,v,mask) do{ret=regmap_update_bits(m->pmic,r,mask,v);if(ret)goto fail;}while(0)
 PMIC_CHANGE(0x128,0x10,0x10); PMIC_CHANGE(0x102,0,3);
 /* Stock digital uplink power and SRC reset sequence, 16 kHz = 0x000a. */
 PMIC_CHANGE(0x712,0,2); PMIC_WRITE(0x4010,0); PMIC_CHANGE(0x712,2,2);
 PMIC_WRITE(0x4026,0); PMIC_WRITE(0x400e,10); PMIC_WRITE(0x4000,0x7f);
 PMIC_WRITE(0x4010,0x201); PMIC_WRITE(0x4020,0x4f); usleep_range(600,900);
 PMIC_WRITE(0x400e,0); usleep_range(600,900); PMIC_WRITE(0x400e,10);usleep_range(600,900);
 PMIC_WRITE(0x4010,0);usleep_range(600,900);PMIC_WRITE(0x4010,0x201);
 /* Stock ADC power; PGA L/R select main microphone input, 18 dB gain. */
 PMIC_WRITE(0x718,0xc);PMIC_WRITE(0x714,0xd92);PMIC_CHANGE(0x71a,0x9000,0x9000);
 PMIC_CHANGE(0x71c,0x27,0xff);usleep_range(1000,1500);PMIC_WRITE(0x71e,0x93);
 PMIC_CHANGE(0x744,0x102b,0x102b);PMIC_WRITE(0x746,0);PMIC_CHANGE(0x72c,0x180,0x180);
 PMIC_CHANGE(0x736,0x33,0x33);
#undef PMIC_WRITE
#undef PMIC_CHANGE
 memset(s->runtime->dma_area,0,s->runtime->dma_bytes);m->last_period=0;m->ticks=0;
 writel(lower_32_bits(s->runtime->dma_addr),m->afe+VUL_BASE);
 writel(lower_32_bits(s->runtime->dma_addr+snd_pcm_lib_buffer_bytes(s)-1),m->afe+VUL_END);
 /* HAL routing table: I03->O09 CONN3[0], I04->O10 CONN3[3]. */
 update(m,CONN3,BIT(0)|BIT(3),BIT(0)|BIT(3));
 /* Actual HAL rate code is 4 for 16 kHz; old vendor header's enum says 3. */
 update(m,DAC1,4<<16,(0xf<<16)|BIT(27)|BIT(28));
 writel((8<<24)|(4<<8)|BIT(3)|BIT(0),m->afe+I2S2);
 return 0;
fail: restore(m);return ret;
}
static int trigger(struct snd_pcm_substream *s,int cmd)
{
 struct mic *m=snd_pcm_substream_chip(s);
 switch(cmd){
 case SNDRV_PCM_TRIGGER_START:
  if(!m->prepared)return -EINVAL;
  update(m,DAC0,BIT(0)|BIT(3),BIT(0)|BIT(3));WRITE_ONCE(m->running,true);
  hrtimer_start(&m->timer,ms_to_ktime(2),HRTIMER_MODE_REL);return 0;
 case SNDRV_PCM_TRIGGER_STOP:
  WRITE_ONCE(m->running,false);update(m,DAC0,0,BIT(3));hrtimer_try_to_cancel(&m->timer);return 0;
 default:return -EINVAL;
 }
}
static snd_pcm_uframes_t pointer(struct snd_pcm_substream *s)
{
 struct mic *m=snd_pcm_substream_chip(s);u32 base=lower_32_bits(s->runtime->dma_addr),cur=readl(m->afe+VUL_CUR);
 return(cur>=base&&cur<base+snd_pcm_lib_buffer_bytes(s))?bytes_to_frames(s->runtime,cur-base):0;
}
static const struct snd_pcm_ops ops={.open=open_pcm,.close=close_pcm,.ioctl=snd_pcm_lib_ioctl,
 .hw_params=params,.hw_free=free_pcm,.prepare=prepare,.trigger=trigger,.pointer=pointer,.mmap=snd_pcm_lib_default_mmap};
static int probe(struct platform_device *p)
{
 struct device *pw;struct snd_pcm *pcm;struct mic *m;int ret;
 m=devm_kzalloc(&p->dev,sizeof(*m),GFP_KERNEL);if(!m)return -ENOMEM;
 m->dev=&p->dev;m->afe=devm_ioremap(&p->dev,0x12070000,0x1000);
 m->infra=devm_ioremap(&p->dev,0x10001000,0x1000);if(!m->afe||!m->infra)return -ENOMEM;
 pw=bus_find_device_by_name(&platform_bus_type,NULL,"1000f000.pwrap");if(!pw)return -EPROBE_DEFER;
 m->pmic=dev_get_regmap(pw,NULL);put_device(pw);if(!m->pmic)return -EPROBE_DEFER;
 hrtimer_setup(&m->timer,tick,CLOCK_MONOTONIC,HRTIMER_MODE_REL);
 ret=dma_coerce_mask_and_coherent(&p->dev,DMA_BIT_MASK(32));if(ret)return ret;
 ret=snd_card_new(&p->dev,-1,"B8KMIC",THIS_MODULE,0,&m->card);if(ret)return ret;
 strscpy(m->card->driver,"b8k-capture",sizeof(m->card->driver));
 strscpy(m->card->shortname,"B8000 microphone probe",sizeof(m->card->shortname));
 ret=snd_pcm_new(m->card,"MT6589 VUL",0,0,1,&pcm);if(ret)goto fail;
 pcm->private_data=m;strscpy(pcm->name,"MT6589 VUL",sizeof(pcm->name));
 snd_pcm_set_ops(pcm,SNDRV_PCM_STREAM_CAPTURE,&ops);
 snd_pcm_set_managed_buffer_all(pcm,SNDRV_DMA_TYPE_DEV,&p->dev,BYTES,BYTES);
 ret=snd_card_register(m->card);if(ret)goto fail;
 platform_set_drvdata(p,m);dev_info(&p->dev,"capture card ready; microphone remains off until PCM prepare\n");return 0;
fail:snd_card_free(m->card);return ret;
}
static void remove_mic(struct platform_device *p)
{struct mic *m=platform_get_drvdata(p);restore(m);hrtimer_cancel(&m->timer);snd_card_free(m->card);}
static struct platform_driver driver={.probe=probe,.remove=remove_mic,.driver={.name=NAME}};
static int __init init_mic(void)
{
 int ret=platform_driver_register(&driver);if(ret)return ret;
 pdev=platform_device_register_simple(NAME,-1,NULL,0);
 if(IS_ERR(pdev)){ret=PTR_ERR(pdev);platform_driver_unregister(&driver);return ret;}return 0;
}
static void __exit exit_mic(void){platform_device_unregister(pdev);platform_driver_unregister(&driver);}
module_init(init_mic);module_exit(exit_mic);
MODULE_LICENSE("GPL");MODULE_DESCRIPTION("B8000-H experimental reversible microphone capture probe");
