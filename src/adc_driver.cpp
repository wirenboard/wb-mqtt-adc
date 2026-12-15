#include "adc_driver.h"

#include <vector>

#include "sysfs_adc.h"

/*
"/devices/" DriverId "/meta/name"                                       = Config.DeviceName
"/devices/" DriverId "/controls/" Config.Channels[i].Id                 = measured voltage
"/devices/" DriverId "/controls/" Config.Channels[i].Id "/meta/order"   = i from Config.Channels[i]
"/devices/" DriverId "/controls/" Config.Channels[i].Id "/meta/type"    = Config.Channels[i].MqttType
"/devices/" DriverId "/controls/" Config.Channels[i].Id "/meta"         = JSON with field "title" (if set):
                                                                          {"en": Config.Channels[i].Title}
*/

//! default scale for file "in_voltageNUMBER_scale"
#define MXS_LRADC_DEFAULT_SCALE_FACTOR 0.451660156

namespace
{
    const char* DriverId = "wb-adc";

    struct TChannelDesc
    {
        std::string MqttId;
        std::string Title;
        std::string MqttType;
        bool Error;
        TChannelReader::Timestamp PublishedTimestamp;
        TChannelReader Reader;

        //! Flag indicating what we should create MQTT control for channel
        bool ShouldCreateControl = true;

        //! Error state published to the control's meta/error
        bool PublishedError = false;
    };

    WBMQTT::TControlArgs MakeControlArgs(const std::string& id,
                                         const std::string& title,
                                         const std::string& type,
                                         size_t order,
                                         const std::string& error)
    {
        auto args = WBMQTT::TControlArgs{}.SetId(id).SetType(type).SetError(error).SetOrder(order).SetReadonly(true);
        if (!title.empty()) {
            args.SetTitle(title);
        }
        return args;
    }

    void CreateControl(WBMQTT::PDriverTx& tx,
                       WBMQTT::TLocalDevice& device,
                       size_t order,
                       const std::string& id,
                       const std::string& title,
                       const std::string& type,
                       const std::string& value,
                       const std::string& error)
    {
        device.CreateControl(tx, MakeControlArgs(id, title, type, order, error).SetRawValue(value)).Wait();
    }

    void AdcWorker(std::atomic_bool* active,
                   WBMQTT::PLocalDevice device,
                   WBMQTT::PDeviceDriver mqttDriver,
                   std::shared_ptr<std::vector<TChannelDesc>> channels,
                   size_t controlOrder,
                   WBMQTT::TLogger& infoLogger,
                   WBMQTT::TLogger& errorLogger)
    {
        bool shouldRemoveUnusedControls = true;
        infoLogger.Log() << "ADC worker thread is started";
        while (*active) {
            auto now = std::chrono::steady_clock::now();

            for (auto& channel: *channels) {
                try {
                    channel.Reader.Poll(now, channel.MqttId + " ");
                    if (channel.Error && channel.Reader.GetLastMeasureTimestamp() != channel.PublishedTimestamp) {
                        infoLogger.Log() << "Channel " << channel.MqttId << " is measured again";
                        channel.Error = false;
                    }
                } catch (const std::exception& er) {
                    if (!channel.Error) {
                        channel.Error = true;
                        errorLogger.Log() << er.what();
                    }
                }
            }

            {
                auto tx = mqttDriver->BeginTx();
                for (auto& channel: *channels) {
                    if (channel.ShouldCreateControl) {
                        CreateControl(tx,
                                      *device,
                                      controlOrder,
                                      channel.MqttId,
                                      channel.Title,
                                      channel.MqttType,
                                      channel.Reader.GetValue(),
                                      channel.Error ? "r" : "");
                        infoLogger.Log() << "Channel " << channel.MqttId << " MQTT controls are created, poll interval "
                                         << channel.Reader.GetPollInterval().count() << " ms";
                        ++controlOrder;
                        channel.ShouldCreateControl = false;
                        channel.PublishedError = channel.Error;
                    } else {
                        if (channel.Error != channel.PublishedError) {
                            channel.PublishedError = channel.Error;
                            device->GetControl(channel.MqttId)->SetError(tx, channel.Error ? "r" : "").Wait();
                        }
                        if (channel.Reader.GetLastMeasureTimestamp() != channel.PublishedTimestamp) {
                            channel.PublishedTimestamp = channel.Reader.GetLastMeasureTimestamp();

                            // update channel value only if it is fresh
                            device->GetControl(channel.MqttId)->SetRawValue(tx, channel.Reader.GetValue()).Wait();
                        }
                    }
                }

                if (shouldRemoveUnusedControls) {
                    device->RemoveUnusedControls(tx);
                    shouldRemoveUnusedControls = false;
                }
            }

            // sleep until next scheduled poll
            auto nextPoll = TChannelReader::Timestamp::max();
            for (auto& channel: *channels) {
                nextPoll = std::min(nextPoll, channel.Reader.GetNextPollTimestamp());
            }

            // use new steady_clock value here for precision
            std::this_thread::sleep_until(nextPoll);
        }
        infoLogger.Log() << "ADC worker thread is stopped";
    }
} // namespace

TADCDriver::TADCDriver(const WBMQTT::PDeviceDriver& mqttDriver,
                       const TConfig& config,
                       WBMQTT::TLogger& errorLogger,
                       WBMQTT::TLogger& debugLogger,
                       WBMQTT::TLogger& infoLogger)
    : MqttDriver(mqttDriver),
      ErrorLogger(errorLogger),
      DebugLogger(debugLogger),
      InfoLogger(infoLogger)
{
    InfoLogger.Log() << "Creating driver MQTT controls";
    auto tx = MqttDriver->BeginTx();
    Device = tx->CreateDevice(WBMQTT::TLocalDeviceArgs{}
                                  .SetId(DriverId)
                                  .SetTitle(config.DeviceName)
                                  .SetIsVirtual(true)
                                  .SetDoLoadPrevious(false))
                 .GetValue();

    size_t controlOrder = 0;
    std::shared_ptr<std::vector<TChannelDesc>> readers(new std::vector<TChannelDesc>());
    for (const auto& channel: config.Channels) {
        std::string sysfsIIODir = FindSysfsIIODir(channel.MatchIIO);
        if (sysfsIIODir.empty()) {
            ErrorLogger.Log() << "Can't fild matching sysfs IIO: " + channel.MatchIIO;
            Device->CreateControl(tx, MakeControlArgs(channel.Id, channel.Title, channel.MqttType, controlOrder, "r"))
                .Wait();
            ++controlOrder;
        } else {
            readers->push_back(TChannelDesc{
                channel.Id,
                channel.Title,
                channel.MqttType,
                false,
                TChannelReader::Timestamp::min(),
                {MXS_LRADC_DEFAULT_SCALE_FACTOR, channel.ReaderCfg, DebugLogger, InfoLogger, sysfsIIODir}});
        }
    }

    Active = true;
    Worker = WBMQTT::MakeThread(
        "ADC worker",
        {[=, this] { AdcWorker(&Active, Device, MqttDriver, readers, controlOrder, InfoLogger, ErrorLogger); }});
}

void TADCDriver::Stop()
{
    if (!Active.exchange(false)) {
        ErrorLogger.Log() << "Attempt to stop already stopped TADCDriver";
        return;
    }

    InfoLogger.Log() << "Stopping...";

    if (Worker->joinable()) {
        Worker->join();
    }
    Worker.reset();

    try {
        MqttDriver->BeginTx()->RemoveDeviceById(DriverId).Sync();
    } catch (const std::exception& e) {
        ErrorLogger.Log() << "Exception during TADCDriver::Stop: " << e.what();
    } catch (...) {
        ErrorLogger.Log() << "Unknown exception during TADCDriver::Stop";
    }
}
