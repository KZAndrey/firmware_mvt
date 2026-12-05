#ifdef MOVETAIN_DETECTION_GPIO_CHANNEL
#include "SinglePortModule.h"
#include "ImpulseOutput.h"
#include "SensorDelivery.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "configuration.h"
#include "main.h"
#include <SHA256.h>

// Frame: magic, operation/receipt, pin, active-high, physical level, ticket,
// command ID, seconds, HMAC-128. The MAC also binds both mesh addresses.
namespace {
using namespace impulse;
constexpr size_t bodySize = 20, frameSize = 36;
using SensorDelivery::get32;
using SensorDelivery::put32;
bool available(uint8_t pin) {
    static const uint8_t supported[] = {3,4,5,6,7,8,12,14,16,18,19,20,21,22,23,24,25,26,27,28,30};
    if (!memchr(supported, pin, sizeof(supported))) return false;
    const auto &rh = moduleConfig.remote_hardware;
    if (rh.enabled) {
        if (rh.allow_undefined_pin_access) return false;
        for (unsigned i=0; i<rh.available_pins_count; ++i)
            if (rh.available_pins[i].gpio_pin == pin) return false;
    }
    if (moduleConfig.detection_sensor.enabled && moduleConfig.detection_sensor.monitor_pin == pin) return false;
    if (config.position.gps_mode != meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT &&
        (pin==20 || pin==22 || pin==24 || pin==config.position.rx_gpio || pin==config.position.tx_gpio)) return false;
    if (moduleConfig.serial.enabled && (pin==6 || pin==8 || pin==moduleConfig.serial.rxd || pin==moduleConfig.serial.txd)) return false;
    return pin != config.device.button_gpio && pin != config.device.buzzer_gpio;
}
void mac(const uint8_t *data, const meshtastic_Channel &ch, uint32_t from, uint32_t to, uint8_t *out) {
    uint8_t endpoints[8];
    put32(endpoints,from); put32(endpoints+4,to);
    SHA256 hash;
    hash.resetHMAC(ch.settings.psk.bytes,ch.settings.psk.size);
    hash.update(data,bodySize); hash.update(endpoints,sizeof(endpoints));
    hash.finalizeHMAC(ch.settings.psk.bytes,ch.settings.psk.size,out,16);
}
bool privateGpio(const meshtastic_Channel &ch) {
    return ch.role != meshtastic_Channel_Role_DISABLED && !strcasecmp(ch.settings.name,"gpio") &&
        (ch.settings.psk.size==16 || ch.settings.psk.size==32);
}
class ImpulseModule : public SinglePortModule, private concurrency::OSThread {
    Output output;
    const uint8_t pin;
    const bool high;
    bool armed;
  public:
    explicit ImpulseModule(uint32_t setting) : SinglePortModule("Impulse",meshtastic_PortNum_DETECTION_SENSOR_APP), OSThread("Impulse"),
        pin(setting >> 1), high(setting & 1),
        armed(setting && setting < 64 && available(pin)) {
        if (armed) {
            digitalWrite(pin,!high);
            pinMode(pin,OUTPUT);
            digitalWrite(pin,!high);
        }
    }
  private:
    void report(uint32_t to, uint32_t token, uint32_t id, Phase phase) {
        const auto &ch=channels.getByName(Channels::gpioChannel);
        if (!privateGpio(ch)) return;
        auto *p=allocDataPacket();
        auto *b=p->decoded.payload.bytes;
        memcpy(b,"MIP1",4); b[4]=0x80|uint8_t(phase); b[5]=pin; b[6]=high; b[7]=output.active()?high:!high;
        put32(b+8,token); put32(b+12,id); put32(b+16,phase==Phase::Started ? output.remainingMs(millis()) : 0);
        mac(b,ch,nodeDB->getNodeNum(),to,b+bodySize);
        p->to=to; p->channel=ch.index; p->want_ack=false; p->decoded.payload.size=frameSize;
        service->sendToMesh(p);
    }
    void tick(uint32_t now) {
        if (output.expire(now)) {
            digitalWrite(pin,!high);
            report(output.actor,output.ticket,output.request,Phase::Done);
        }
    }
    int32_t runOnce() override {
        if (!armed) return disable();
        tick(millis());
        return output.phase==Phase::Started ? 25 : 2000;
    }
    ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override {
        const auto *b=mp.decoded.payload.bytes;
        if (!armed || mp.decoded.payload.size!=frameSize || memcmp(b,"MIP1",4) || (b[4]&0x80) || b[5]!=pin ||
            !mp.from || mp.to!=nodeDB->getNodeNum() || mp.pki_encrypted) return ProcessMessage::CONTINUE;
        const auto &ch=channels.getByName(Channels::gpioChannel);
        if (!privateGpio(ch) || mp.channel!=ch.index) return ProcessMessage::CONTINUE;
        uint8_t expected[16], difference=0;
        mac(b,ch,mp.from,mp.to,expected);
        for(unsigned i=0;i<16;i++) difference |= expected[i]^b[bodySize+i];
        if(difference) return ProcessMessage::CONTINUE;
        const auto action=Action(b[4]);
        const auto id=get32(b+12), token=get32(b+8), seconds=get32(b+16), now=uint32_t(millis());
        tick(now);
        if (!id || b[7] || !available(pin)) return ProcessMessage::STOP;
        if (action==Action::Probe && !token && !seconds) {
            uint32_t nonce;
            do { nonce=uint32_t(random()) ^ (uint32_t(random())<<16); } while(!nonce || nonce==output.ticket);
            output.offer(mp.from,nonce,now);
            report(mp.from,nonce,id,Phase::Ready);
        } else if (action==Action::Status && token && !seconds) {
            report(mp.from,token,id,output.status(mp.from,token,id));
        } else {
            bool changed=false;
            const auto phase = b[6]==high ? output.apply(mp.from,token,id,action,seconds,now,changed) : Phase::Rejected;
            if(changed) {
                digitalWrite(pin,output.active()?high:!high);
                setIntervalFromNow(1);
            }
            report(mp.from,token,id,phase);
        }
        return ProcessMessage::STOP;
    }
};
}
void setupImpulseModule() {
    const uint32_t first = config.device.impulse_output;
    const uint32_t second = config.device.impulse_output_2;
    if (first && first < 64)
        new ImpulseModule(first);
    // A conflicting or invalid second assignment must never drive the first output.
    if (second && second < 64 && (first >> 1) != (second >> 1))
        new ImpulseModule(second);
}
#endif
