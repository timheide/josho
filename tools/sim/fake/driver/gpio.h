#pragma once
typedef int gpio_num_t;
enum { GPIO_NUM_0=0,GPIO_NUM_1=1,GPIO_NUM_2=2,GPIO_NUM_3=3,GPIO_NUM_4=4,GPIO_NUM_5=5,
       GPIO_NUM_8=8,GPIO_NUM_38=38,GPIO_NUM_39=39,GPIO_NUM_40=40 };
static inline void gpio_set_level(int p,int l){ (void)p;(void)l; }
