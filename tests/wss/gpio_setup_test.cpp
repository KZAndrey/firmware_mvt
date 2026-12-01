#include "modules/MvtGpioSetup.h"
#include <cassert>
#include <cstdio>

int main() {
    struct Table {unsigned channels_count=3; meshtastic_Channel channels[3]={};} table;
    table.channels[0].role=meshtastic_Channel_Role_PRIMARY;
    strcpy(table.channels[0].settings.name,"LongFast");
    table.channels[1].settings.uplink_enabled=true; // Reserved, disabled slot
    uint8_t raw[32]={42}; char revision[65]={}; int slot=-1;
    auto run=[&](const char *expected="",size_t n=32){
        return mvtPrepareGpio(table,0,raw,n,expected,revision,slot,
            [&](int i){return table.channels[i].settings.psk.size==n && !memcmp(table.channels[i].settings.psk.bytes,raw,n);},
            [&](int i,char (&tag)[65]){snprintf(tag,65,"slot%d-key%d",i,table.channels[i].settings.psk.bytes[0]);return true;});
    };
    assert(!strcmp(run(),"CREATED"));assert(slot==2);
    assert(!strcmp(table.channels[0].settings.name,"LongFast") && table.channels[1].settings.uplink_enabled);
    assert(table.channels[2].role==meshtastic_Channel_Role_SECONDARY && !strcmp(table.channels[2].settings.name,"gpio"));
    auto saved=table;assert(!strcmp(run(),"READY") && !memcmp(&saved,&table,sizeof(table)));
    raw[0]=43;assert(!strcmp(run(),"CONFLICT") && !memcmp(&saved,&table,sizeof(table)));
    assert(!strcmp(run("stale"),"CONFLICT"));assert(!strcmp(run("slot2-key42"),"UPDATED"));
    assert(table.channels[2].settings.psk.bytes[0]==43);
    strcpy(table.channels[2].settings.name,"other");
    assert(!strcmp(run("slot2-key42"),"CHANGED"));assert(!strcmp(run(),"FULL"));
    strcpy(table.channels[0].settings.name,"gpio");assert(!strcmp(run(),"PRIMARY"));
    strcpy(table.channels[2].settings.name,"gpio");assert(!strcmp(run(),"AMBIGUOUS"));
    assert(!strcmp(run("",1),"INVALID_KEY"));
    puts("PASS GPIO setup: create, preserve, idempotency, conflict, replace, stale confirmation, full, primary and duplicate channels");
}
