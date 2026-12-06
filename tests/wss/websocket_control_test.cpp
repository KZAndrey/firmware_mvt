#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>
enum {WS_TRANSPORT_OPCODES_PING=9,WS_TRANSPORT_OPCODES_PONG=10,WS_TRANSPORT_OPCODES_FIN=128};
struct Config{int network_timeout_ms=1000;} config;
struct Client{int control_transport=1;Config *config=&::config;};
using esp_websocket_client_handle_t=Client*;
uint32_t now=0;uint32_t _tick_get_ms(){return now;}
void esp_fill_random(void *p,size_t n){memset(p,0x53,n);}
std::string stage;void mvt_ws_diagnostic(Client*,const char *s,int,int){stage=s;}
int result=999,writeCount=0;std::vector<unsigned char> wire;
std::string lastLog;
#define ESP_LOGE(tag, format, ...) do { char line[200]; snprintf(line,sizeof(line),format,__VA_ARGS__); lastLog=line; } while (0)
std::vector<int> scriptedWrites;
int esp_transport_write(int,const char *p,int n,int timeout){
 assert(timeout>0&&timeout<=1000);++writeCount;now+=10;
 int count=result==999?n:result;
 if (!scriptedWrites.empty()) {
     count=scriptedWrites.front();
     scriptedWrites.erase(scriptedWrites.begin());
 }
 if(count>0)wire.insert(wire.end(),p,p+count);
 return count;
}
#include "../../src/platform/esp32/mvt_websocket_control.inc"
int main(){Client c;
 assert(mvt_websocket_send_control(&c,9,nullptr,0));assert(wire.size()==6&&wire[0]==0x89&&wire[1]==0x80);
 for (int accepted : {0, 2}) {
     wire.clear(); writeCount=0; stage.clear(); lastLog.clear();
     if (accepted) scriptedWrites.push_back(accepted);
     scriptedWrites.push_back(0);
     assert(!mvt_websocket_send_control(&c,9,nullptr,0));
     assert(stage=="ping_write" && wire.size()==size_t(accepted));
     assert(writeCount==(accepted ? 2 : 1) && scriptedWrites.empty());
     const std::string expected=accepted
         ? "opcode=9 accepted=2 total=6 ret=0 call_ms=10 elapsed_ms=20 call_budget_ms=990"
         : "opcode=9 accepted=0 total=6 ret=0 call_ms=10 elapsed_ms=10 call_budget_ms=1000";
     assert(lastLog=="MVT_WSS_CONTROL "+expected);
 }
 for(int error:{0,-1}){result=error;stage.clear();assert(!mvt_websocket_send_control(&c,10,nullptr,0));assert(stage=="pong_write");}
 result=2;wire.clear();assert(mvt_websocket_send_control(&c,10,"ab",2));assert(wire.size()==8&&wire[6]==('a'^0x53)&&wire[7]==('b'^0x53));
 result=999;wire.clear();std::string payload(125,'x');assert(mvt_websocket_send_control(&c,10,payload.data(),125));assert(wire.size()==131);
 assert(!mvt_websocket_send_control(&c,10,payload.data(),126));
 puts("PASS control frames: empty success, timeout/error, partial writes, mask and 125-byte limit");
}
