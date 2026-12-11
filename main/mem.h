// main/mem.h —— v1.7 对话记忆:LLM <mem> 标记剔除入 NVS,每轮注入 system 尾部。
// 存储:NVS prov 命名空间键 "mem",条目 \n 分隔,上限 20 条 / 总长 1536B,超限丢最旧。
#pragma once
#include <stddef.h>

int      mem_load(char *buf, size_t cap);    // 读全量原文(\n 分隔),返回字节数,无/失败=0
int      mem_prompt(char *buf, size_t cap);  // 生成注入段 "\n[我记得的]\n- 条目…",空记忆=0
size_t   mem_extract(char *buf, size_t len); // 剔除 <mem>…</mem> 段并逐条 mem_add;<mem> 无闭合则截断,返回新长度
int      mem_add(const char *entry);         // 追加一条:trim/去<>/60B UTF-8 截断/去重/上限,0=成功
void     mem_capture_user(const char *user_text); // v1.7.1:用户原话含「记住/记一下/备忘/别忘」时直存关键词后内容(LLM 不吐 <mem> 的兜底)
void     mem_replace(const char *blob);      // 配网页整体写回:按行归一化(去重/上限),空串=清空
void     mem_clear(void);
