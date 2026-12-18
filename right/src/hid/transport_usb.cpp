extern "C" {
#include "debug.h"
#include "device.h"
#include "event_scheduler.h"
#include "key_states.h"
#include "logger.h"
#include "power_mode.h"
#include "timer.h"
#include "usb_report_updater.h"
#include "usb_semaphore.h"
#include "usb_state.h"
#include "user_logic.h"
#ifdef __ZEPHYR__
    #include "device_state.h"
    #include <zephyr/kernel.h>
#else
    #include "buspal/bus_pal_hardware.h"
    #include "trace.h"
#endif
}
#ifdef __ZEPHYR__
    #include "usb/df/vendor/zephyr/udc_mac.hpp"
#else
    #include "usb/df/vendor/nxp/mcux_mac.hpp"
#endif
#include "command_app.hpp"
#include "controls_app.hpp"
#include "keyboard_app.hpp"
#include "mouse_app.hpp"
#include "usb/df/class/hid.hpp"
#include "usb/df/config_factory.hpp"
#include "usb/df/device.hpp"
#include "usb/df/vendor/microsoft/os_extension.hpp"
#include "usb/df/vendor/microsoft/xinput.hpp"
#include <magic_enum/magic_enum.hpp>

static uint8_t usb_serial_number[5]{};

constexpr usb::product_info product_info{CONFIG_USB_DEVICE_VID, CONFIG_USB_DEVICE_MANUFACTURER,
    CONFIG_USB_DEVICE_PID, CONFIG_USB_DEVICE_PRODUCT,
    usb::version(CONFIG_USB_DEVICE_PRODUCT_VERSION >> 8, CONFIG_USB_DEVICE_PRODUCT_VERSION),
    usb_serial_number};

struct usb_manager {
    static auto &mac() { return instance().mac_; }
    static usb::df::device &device() { return instance().device_; }
    static bool active() { return device().is_open(); }
    static bool ms_host() { return instance().ms_enum_.msos2_support(); }

    static usb_manager &instance()
    {
        static usb_manager um;
        return um;
    }

    void select_config()
    {
        // pretend that the device is disconnected
        if (device().is_open()) {
            const unsigned bus_reset_delay_ms = 100;
            device().close();
#ifdef __ZEPHYR__
            k_msleep(bus_reset_delay_ms);
#else
            // TODO: use non-blocking delay
            SDK_DelayAtLeastUs(bus_reset_delay_ms * 1000, SystemCoreClock);
#endif
        }

        using namespace usb::df;

        static constexpr auto speed = usb::speed::FULL;
        static usb::df::hid::function usb_kb{
            keyboard_app::usb_handle(), usb::hid::boot_protocol_mode::KEYBOARD};
        static usb::df::hid::function usb_mouse{mouse_app::usb_handle()};
        static usb::df::hid::function usb_command{command_app::usb_handle()};
        static usb::df::hid::function usb_controls{controls_app::usb_handle()};

        constexpr auto config_header =
            config::header(config::power::bus(500, config::remote_wakeup));

        static const auto base_config = config::make_config(config_header,
            usb_kb.config_entry(speed, usb::endpoint::address(0x81), 1),
            usb_mouse.config_entry(speed, usb::endpoint::address(0x82), 1),
            usb_command.config_entry(speed, usb::endpoint::address(0x83), 8),
            usb_controls.config_entry(speed, usb::endpoint::address(0x84), 1));

        device_.set_config(base_config);
        device_.open();
        UsbState_SetHostSuspended(mac_.power_state() == usb::power::state::L2_SUSPEND);
    }

    usb_manager() = default;

    static void power_state_cbk(usb::df::device &dev, usb::df::device::event ev)
    {
        using event = enum usb::df::device::event;
        if ((ev & event::POWER_STATE_CHANGE) != event::NONE) {
            switch (dev.power_state()) {
            case usb::power::state::L2_SUSPEND:
#if DEVICE_IS_UHK60
                if (dev.configured()) {
                    UsbState_SetHostSuspended(true);
                }
#else
                UsbState_SetHostSuspended(true);
#endif
                break;
            case usb::power::state::L0_ON:
                UsbState_SetHostSuspended(false);
                if (dev.configured()) {

                    // After our own remote wakeup the bus counts as awake at once, with the waking key still down.
                    EventScheduler_Schedule(
                        Timer_GetCurrentTime() + 1000, EventSchedulerEvent_ResendUsbState, "usb awake");
                }
                break;
            case usb::power::state::L3_OFF:
                // Detached - there is no host to be suspended. Leaving the flag set
                // would make it stale until the next enumeration, which only stays
                // harmless as long as every reader also checks UsbState_TransportUp.
                UsbState_SetHostSuspended(false);
                break;
            default:
                break;
            }
        }
        if ((ev & event::CONFIGURATION_CHANGE) != event::NONE) {
            // reset the semaphore on USB configuration or reset
            UsbSemaphore_ClearSink(ReportSink_Usb);

            if (dev.configured()) {
                // A host that just selected a configuration is awake and listening.
                // Reconfiguration also clears the host's remote wakeup arming, so a
                // stale suspended state here would make USB_RemoteWakeup() fail with
                // EPERM indefinitely.
                UsbState_SetHostSuspended(false);
            }
        }
    }

#ifdef __ZEPHYR__
    usb::df::zephyr::udc_mac mac_{DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 256};
#else
    std::array<uint8_t, 128> ctrl_buffer;
    usb::df::nxp::mcux_mac mac_{usb::df::nxp::mcux_mac::khci(ctrl_buffer)};
#endif
    usb::df::microsoft::alternate_enumeration<usb::speeds(usb::speed::FULL)> ms_enum_{};
    usb::df::device_instance<usb::speeds(usb::speed::FULL)> device_{
        mac_, product_info, ms_enum_,
        usb::df::device::power_event_delegate::create<power_state_cbk>()};
};

#ifndef __ZEPHYR__
extern "C" void USB0_IRQHandler(void)
{
    ISR_LIFE_START(usb);
    Trace_Printc("<i6");
    if (usb::df::nxp::mcux_mac::notification_routing) {
        usb_manager::mac().handle_irq();
    } else {
        USB_DeviceKhciIsrFunction(BuspalCompositeUsbDevice.device_handle);
    }
    Trace_Printc(">");
    ISR_LIFE_END(usb);
    SDK_ISR_EXIT_BARRIER;
}
#endif

extern "C" void USB_Enable()
{
    assert(!usb_manager::active());
    usb_manager::instance().select_config();
}

extern "C" void USB_Reconfigure()
{
    if (usb_manager::active()) {
        usb_manager::instance().select_config();
    }
}

extern "C" bool USB_RemoteWakeup()
{
    auto err = usb_manager::instance().device().remote_wakeup();
    if (err.to_int() == -1 /* not permitted */) {
        if (usb_manager::mac().power_state() == usb::power::state::L0_ON) {
            UsbState_SetHostSuspended(false);
        }
        LogInf("USB: remote wakeup not permitted, usb suspended: %d\n", UsbState_HostIsSuspended);
    } else if (err != usb::result::ok) {
        LogErr("USB: remote wakeup request failed: %d\n", err.to_int());
    } else {
        LogInf("USB: remote wakeup request succeeded\n");
    }
    return err == usb::result::ok;
}

extern "C" bool USB_IsMsHost(void)
{
    return usb_manager::ms_host();
}

extern "C" void USB_SetSerialNumber(uint32_t serialNumber)
{
    const uint8_t serialNumberByteCount = 5;

    static_assert(
        sizeof(usb_serial_number) >= serialNumberByteCount, "usb_serial_number size is too small");

    // Convert each pair of decimal digits into a single byte
    for (uint8_t i = serialNumberByteCount - 1; i < 255; --i) {
        uint8_t byte = 0;
        for (uint8_t j = 0; j < 2; ++j) {
            uint8_t digit = serialNumber % 10;
            serialNumber /= 10;

            byte |= digit << (j * 4);
        }

        usb_serial_number[i] = byte;
    }
}
