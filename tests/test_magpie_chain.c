#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../main/magpie_chain.h"
int main(void){
 char u[160];
 assert(magpie_chat_url(u,sizeof(u),"http://192.168.5.4:3425")>0);
 assert(!strcmp(u,"http://192.168.5.4:3425/v1/chat/completions"));
 assert(magpie_chat_url(u,sizeof(u),"http://x/")>0 && !strcmp(u,"http://x/v1/chat/completions"));
 assert(magpie_cfg_valid("http://192.168.5.4:3425","sk-magpie-key-x","opencode/model"));
 assert(magpie_cfg_valid("http://x","k","glm-4.7-flash"));   // item84:模型名可不含 '/'
 assert(!magpie_cfg_valid("ftp://x","k","a/b"));
 assert(!magpie_cfg_valid("http://x","k","bad model"));
 assert(!magpie_cfg_valid("http://x","","model"));
 assert(magpie_chain_order(true,0)==0 && magpie_chain_order(true,1)==1);
 assert(magpie_chain_order(false,0)==1);
 assert(MAGPIE_TIMEOUT_MS<=8000);
 puts("magpie chain checks: PASS"); return 0;
}
