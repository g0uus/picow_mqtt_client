/**
 * Copyright (c) 2022 Raspberry Pi (Trading) Ltd.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

//
// Created by elliot on 25/05/24.
//
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "pico/unique_id.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/adc.h"
#include "lwip/apps/mqtt.h"
#include "lwip/apps/mqtt_priv.h" // needed to set hostname
#include "lwip/dns.h"
#include "lwip/altcp_tls.h"

#include "MQTT.hpp"

#include <algorithm>
#include <string>
#include <string_view>


// Temperature
#ifndef TEMPERATURE_UNITS
#define TEMPERATURE_UNITS 'C' // Set to 'F' for Fahrenheit
#endif

#ifndef MQTT_SERVER
#error Need to define MQTT_SERVER
#endif

// This file includes your client certificate for client server authentication
#ifdef MQTT_CERT_INC
#include MQTT_CERT_INC
#endif

#ifndef MQTT_TOPIC_LEN
#define MQTT_TOPIC_LEN 100
#endif

typedef struct {
    mqtt_client_t* mqtt_client_inst;
    struct mqtt_connect_client_info_t mqtt_client_info;
    char data[MQTT_OUTPUT_RINGBUF_SIZE];
    char topic[MQTT_TOPIC_LEN];
    uint32_t len;
    ip_addr_t mqtt_server_address;
    bool connect_done;
    int subscribe_count;
    bool stop_client;
} MQTT_CLIENT_DATA_T;

#ifndef DEBUG_printf
#ifndef NDEBUG
#define DEBUG_printf printf
#else
#define DEBUG_printf(...)
#endif
#endif

#ifndef INFO_printf
#define INFO_printf printf
#endif

#ifndef ERROR_printf
#define ERROR_printf printf
#endif

class dummy {};

#if 1

// App specific settings
// how often to measure our temperature
constexpr auto TEMP_WORKER_TIME_S = 10;
constexpr auto MEM_WORKER_TIME_S = 60;

// keep alive in seconds
constexpr auto MQTT_KEEP_ALIVE_S = 60;

// topic used for last will and testament
constexpr auto MQTT_WILL_TOPIC = "/online";
constexpr auto MQTT_WILL_MSG = "0";
constexpr auto MQTT_WILL_QOS = 1;

#endif

#ifndef MQTT_DEVICE_NAME
#define MQTT_DEVICE_NAME "pico"
#endif

// Set to 1 to add the client name to topics, to support multiple devices using the same server
#ifndef MQTT_UNIQUE_TOPIC
#define MQTT_UNIQUE_TOPIC 1
#endif

///////////////////////
// find total nd free memory on a pico
//
#include <malloc.h>

uint32_t getTotalHeap(void) {
   extern char __StackLimit, __bss_end__;
   
   return &__StackLimit  - &__bss_end__;
}

uint32_t getFreeHeap(void) {
   struct mallinfo m = mallinfo();

   return getTotalHeap() - m.uordblks;
}
////////


const char * lwip_errToTxt(err_t err)
{
    switch (err) {
        case ERR_OK: return "OK";
        case ERR_MEM: return "Out of Memory";
        case ERR_BUF: return "Buffer Error";
        case ERR_TIMEOUT: return "Timeout";
        case ERR_RTE: return "Routing Problem";
        case ERR_INPROGRESS: return "Operation  in progress";
        case ERR_VAL: return "Illegal value";
        case ERR_WOULDBLOCK: return "Would Block";
        case ERR_USE: return "Address in use";
        case ERR_ALREADY:   return "Alread connecting";
        case ERR_ISCONN: return "Conn already established";
        case ERR_CONN: return "Not Connected";
        case ERR_IF: return "Low-level netif error";
        case ERR_ABRT: return "Connection  aborted";
        case ERR_RST: return "Connection  Reset";
        case ERR_CLSD:  return "Connection Closed";
        case ERR_ARG: return "Illegal Argument";
        default:
        {
            static char buffer[20]{0};
            snprintf(buffer,sizeof buffer, "lwip error : %d", err);
            return buffer;
        }
    }
}
/* References for this implementation:
 * raspberry-pi-pico-c-sdk.pdf, Section '4.1.1. hardware_adc'
 * pico-examples/adc/adc_console/adc_console.c */
static float read_onboard_temperature(const char unit) {

    /* 12-bit conversion, assume max value == ADC_VREF == 3.3 V */
    const auto conversionFactor = 3.3f / (1 << 12);

    const auto adc = static_cast<float>(adc_read()) * conversionFactor;
    const auto tempC = 27.0f - (adc - 0.706f) / 0.001721f;

    if (unit == 'C' || unit != 'F') {
        return tempC;
    } else if (unit == 'F') {
        return tempC * 9 / 5 + 32;
    }

    return -1.0f;
}

static void pub_request_cb(__unused void *arg, err_t err) {
    if (err != 0) {
        ERROR_printf("pub_request_cb failed %d - %s\n",
            err,
            lwip_errToTxt(err)
        );
    }
}

static const char *full_topic(MQTT_CLIENT_DATA_T *state, const char *name) {
#if MQTT_UNIQUE_TOPIC
    static char full_topic[MQTT_TOPIC_LEN];
    snprintf(full_topic, sizeof(full_topic), "%s%s", state->mqtt_client_info.client_id, name);
    return full_topic;
#else
    return name;
#endif
}

std::string full_topic_str(MQTT_CLIENT_DATA_T *state, const char *name) {
#if MQTT_UNIQUE_TOPIC
    std::string fullTopic(state->mqtt_client_info.client_id);
    fullTopic += name;
    return fullTopic;
#else
    return std::string(name);
#endif
}

static void control_led(MQTT_CLIENT_DATA_T *state, bool on) {
    // Publish state on /state topic and on/off led board
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on );

    const char* message = on ? "On" : "Off";
    mqtt_publish(state->mqtt_client_inst, 
        full_topic_str(state, "/led/state").c_str(), 
        message, strlen(message), 
        MQTT_PUBLISH_QOS, 
        MQTT_PUBLISH_RETAIN,
        pub_request_cb, state);
}

static void publish_temperature(MQTT_CLIENT_DATA_T *state) {
    static float old_temperature{0};
    const auto temperature = read_onboard_temperature(TEMPERATURE_UNITS);
#if 1

    if (temperature != old_temperature) {
        auto temperature_key = full_topic_str(state, "/temperature");
        old_temperature = temperature;
        // Publish temperature on /temperature topic
        char temp_str[16];
        snprintf(temp_str, sizeof(temp_str), "%.2f", temperature);
        INFO_printf("Publishing %s to %s\n", temp_str, temperature_key.c_str());
        mqtt_publish(state->mqtt_client_inst,
            temperature_key.c_str(),
            temp_str, strlen(temp_str),
            MQTT_PUBLISH_QOS,
            MQTT_PUBLISH_RETAIN,
            pub_request_cb, state);
    }
#else
    auto temperature_key = full_topic(state, "/temperature");
    const auto temperature = read_onboard_temperature(TEMPERATURE_UNITS);
    if (temperature != old_temperature) {
        old_temperature = temperature;
        // Publish temperature on /temperature topic
        char temp_str[16];
        snprintf(temp_str, sizeof(temp_str), "%.2f", temperature);
        INFO_printf("Publishing %s to %s\n", temp_str, temperature_key);
        mqtt_publish(state->mqtt_client_inst, temperature_key, temp_str, strlen(temp_str), MQTT_PUBLISH_QOS, MQTT_PUBLISH_RETAIN, pub_request_cb, state);
    }
#endif
}

static void pubish_uptime(MQTT_CLIENT_DATA_T* state)
{
    char buf[11];
    snprintf(buf, sizeof(buf), "%u", to_ms_since_boot(get_absolute_time()) / 1000);
    mqtt_publish(state->mqtt_client_inst,
        full_topic_str(state, "/uptime").c_str(),
        buf, strlen(buf),
        MQTT_PUBLISH_QOS,
        MQTT_PUBLISH_RETAIN,
        pub_request_cb, state);
}

static void sub_request_cb(void *arg, err_t err) {
    MQTT_CLIENT_DATA_T* state = (MQTT_CLIENT_DATA_T*)arg;
    if (err != 0) {
        panic("subscribe request failed %d", err);
    }
    state->subscribe_count++;
}

static void unsub_request_cb(void *arg, err_t err) {
    MQTT_CLIENT_DATA_T* state = (MQTT_CLIENT_DATA_T*)arg;
    if (err != 0) {
        panic("unsubscribe request failed %d", err);
    }
    state->subscribe_count--;
    assert(state->subscribe_count >= 0);

    // Stop if requested
    if (state->subscribe_count <= 0 && state->stop_client) {
        mqtt_disconnect(state->mqtt_client_inst);
    }
}

static void sub_unsub_topics(MQTT_CLIENT_DATA_T* state, bool sub) {
    const mqtt_request_cb_t cb = sub ? sub_request_cb : unsub_request_cb;
    mqtt_sub_unsub(state->mqtt_client_inst,
        full_topic_str(state, "/led").c_str(),
        MQTT_SUBSCRIBE_QOS, cb, state, sub);
    mqtt_sub_unsub(state->mqtt_client_inst,
        full_topic_str(state, "/print").c_str(),
        MQTT_SUBSCRIBE_QOS, cb, state, sub);
    mqtt_sub_unsub(state->mqtt_client_inst,
        full_topic_str(state, "/ping").c_str(),
        MQTT_SUBSCRIBE_QOS, cb, state, sub);
    mqtt_sub_unsub(state->mqtt_client_inst,
        full_topic_str(state, "/exit").c_str(),
        MQTT_SUBSCRIBE_QOS, cb, state, sub);
}



// may no longer work if no prefix!
static void mqtt_incoming_data_cb(void *arg, const u8_t *data, u16_t len, u8_t flags) {
    MQTT_CLIENT_DATA_T* state = (MQTT_CLIENT_DATA_T*)arg;
#if MQTT_UNIQUE_TOPIC
    const char *basic_topic = state->topic + strlen(state->mqtt_client_info.client_id) + 1;
#else
    const char *basic_topic = state->topic;
#endif
using std::string_view;
// following will result in buffer overflow if the topic is too long, but this is just an example   
    strncpy(state->data, (const char *)data, 
        std::min(len, (u16_t)(sizeof(state->data) - 1)));
    state->len = len;
    state->data[len] = '\0';

    DEBUG_printf("Topic: %s, Message: %s\n", state->topic, state->data);
    DEBUG_printf("Basic topic: %s\n", basic_topic);
    DEBUG_printf("Data length: %d\n", len);

    string_view basic_topic_sv{basic_topic};
    string_view data_sv{state->data, len};
    if (basic_topic_sv == "led")
    {
        if (lwip_stricmp((const char *)state->data, "On") == 0 || data_sv == "1")
            control_led(state, true);
        else if (lwip_stricmp((const char *)state->data, "Off") == 0 || data_sv == "0")
            control_led(state, false);
    } else if (basic_topic_sv == "print") {
        INFO_printf("%.*s\n", len, data);
    } else if (basic_topic_sv == "ping") { // respond with uptime
#if 1
        pubish_uptime(state);
#else
        char buf[11];
        snprintf(buf, sizeof(buf), "%u", to_ms_since_boot(get_absolute_time()) / 1000);
        mqtt_publish(state->mqtt_client_inst,
            full_topic_str(state, "/uptime").c_str(),
            buf, strlen(buf),
            MQTT_PUBLISH_QOS,
            MQTT_PUBLISH_RETAIN,
            pub_request_cb, state);
#endif
    } else if (basic_topic_sv == "exit") {
        state->stop_client = true; // stop the client when ALL subscriptions are stopped
        sub_unsub_topics(state, false); // unsubscribe
    }

}

//
// what does this achieve?
// The mqtt client API requires static functions, but we want to use member functions to handle callbacks so that we can easily access instance data. The static functions just cast the void* arg to our instance and call the member function. The member functions are virtual so that they can be overridden in a subclass if desired, but they could just as easily not be virtual if we don't need that functionality.
// it copies the incoming topic to the state struct, and then the data callback can parse the topic to determine what to do with the message. This is a bit clunky but it works with the mqtt client API. An alternative would be to have a single callback that handles both the topic and data, but that would require more changes to the mqtt client API and is not how it is designed to be used.
//
static void mqtt_incoming_publish_cb(void *arg, const char *topic, u32_t tot_len) {
    MQTT_CLIENT_DATA_T* state = (MQTT_CLIENT_DATA_T*)arg;
    strncpy(state->topic, topic, sizeof(state->topic));
}

static void temperature_worker_fn(async_context_t *context, async_at_time_worker_t *worker) {
    MQTT_CLIENT_DATA_T* state = (MQTT_CLIENT_DATA_T*)worker->user_data;
    publish_temperature(state);
    pubish_uptime(state);
    async_context_add_at_time_worker_in_ms(context, worker, TEMP_WORKER_TIME_S * 1000);
}
static async_at_time_worker_t temperature_worker = { .do_work = temperature_worker_fn };

static void memory_worker_fn(async_context_t *context, async_at_time_worker_t *worker)
{
    MQTT_CLIENT_DATA_T* state = (MQTT_CLIENT_DATA_T*)worker->user_data;
    const auto tot_mem{getTotalHeap()};
    const auto free_mem{getFreeHeap()};
    INFO_printf("Uptime: %uS, Total Heap: %u, Free Heap %u (%.2f%%)\n",
        to_ms_since_boot(get_absolute_time()) / 1000,
        tot_mem,
        free_mem,
        (free_mem*100.0/tot_mem)
    );
    async_context_add_at_time_worker_in_ms(context, worker, MEM_WORKER_TIME_S * 1000);
}
static async_at_time_worker_t memory_worker = { .do_work = memory_worker_fn };

static void mqtt_connection_cb(mqtt_client_t *client, void *arg, mqtt_connection_status_t status) {
    auto state = static_cast<MQTT_CLIENT_DATA_T*>(arg);
    if (status == MQTT_CONNECT_ACCEPTED) {
        state->connect_done = true;
        sub_unsub_topics(state, true); // subscribe;

        // indicate online
        if (state->mqtt_client_info.will_topic) {
            mqtt_publish(state->mqtt_client_inst,
                state->mqtt_client_info.will_topic,
                "1", 1,     // Will message must be a string, so "1" for online and "0" for offline
                MQTT_WILL_QOS,
                true,
                pub_request_cb, state);
        }

        // start the worker to publish temperature, we do this here so that we only publish when we are connected, 
        // and we stop publishing when we are disconnected. 
        // An alternative would be to keep the worker running and just have it check if we are connected before publishing, 
        // but this is simpler and ensures we don't miss any temperature changes while disconnected.
        // Publish temperature every 10 sec if it's changed
        temperature_worker.user_data = state;
        async_context_add_at_time_worker_in_ms(cyw43_arch_async_context(), &temperature_worker, 0);
    } else if (status == MQTT_CONNECT_DISCONNECTED) {
        if (!state->connect_done) {
            panic("Failed to connect to mqtt server");
        }
    }   else {
        panic("Unexpected connection status - %d", status);
    }
}

static void start_client(MQTT_CLIENT_DATA_T *state) {
#if LWIP_ALTCP && LWIP_ALTCP_TLS
    const int port = MQTT_TLS_PORT;
    INFO_printf("Using TLS\n");
#else
    const int port = MQTT_PORT;
    INFO_printf("Warning: Not using TLS\n");
#endif

    state->mqtt_client_inst = mqtt_client_new();
    if (!state->mqtt_client_inst) {
        panic("MQTT client instance creation error");
    }
    INFO_printf("IP address of this device %s\n", ipaddr_ntoa(&(netif_list->ip_addr)));
    INFO_printf("Connecting to mqtt server at %s\n", ipaddr_ntoa(&state->mqtt_server_address));

    cyw43_arch_lwip_begin();
    if (mqtt_client_connect(state->mqtt_client_inst, 
            &state->mqtt_server_address, port,
            mqtt_connection_cb,state, 
            &state->mqtt_client_info) != ERR_OK) {
        panic("MQTT broker connection error");
    }
#if LWIP_ALTCP && LWIP_ALTCP_TLS
    // This is important for MBEDTLS_SSL_SERVER_NAME_INDICATION
    mbedtls_ssl_set_hostname(altcp_tls_context(state->mqtt_client_inst->conn), MQTT_SERVER);
#endif
    mqtt_set_inpub_callback(state->mqtt_client_inst,
        mqtt_incoming_publish_cb, 
        mqtt_incoming_data_cb,
        state);
    cyw43_arch_lwip_end();
}

// Call back with a DNS result
static void dns_found(const char *hostname, const ip_addr_t *ipaddr, void *arg) {
    MQTT_CLIENT_DATA_T *state = (MQTT_CLIENT_DATA_T*)arg;
    if (ipaddr) {
        state->mqtt_server_address = *ipaddr;
        start_client(state);
    } else {
        panic("dns request failed");
    }
}

int main(void) {
    stdio_init_all();
    INFO_printf("mqtt client starting\n");
    INFO_printf("Build Time: %s %s\n", __DATE__, __TIME__);

    adc_init();
    adc_set_temp_sensor_enabled(true);
    adc_select_input(4);

    static MQTT_CLIENT_DATA_T state;

    if (cyw43_arch_init()) {
        panic("Failed to inizialize CYW43");
    }

    // Use board unique id
    char unique_id_buf[5];
    pico_get_unique_board_id_string(unique_id_buf, sizeof(unique_id_buf));
    for(auto i=0; i < sizeof(unique_id_buf) - 1; i++) {
        unique_id_buf[i] = tolower(unique_id_buf[i]);
    }

    // Generate a unique name, e.g. pico1234
    const auto client_id = std::string(MQTT_DEVICE_NAME) + unique_id_buf;
#if false
    char client_id_buf[sizeof(MQTT_DEVICE_NAME) + sizeof(unique_id_buf) - 1];
    memcpy(&client_id_buf[0], MQTT_DEVICE_NAME, sizeof(MQTT_DEVICE_NAME) - 1);
    memcpy(&client_id_buf[sizeof(MQTT_DEVICE_NAME) - 1], unique_id_buf, sizeof(unique_id_buf) - 1);
    client_id_buf[sizeof(client_id_buf) - 1] = 0;
    INFO_printf("Device name %s\n", client_id_buf);
#endif
    INFO_printf("Device name %s\n", client_id.c_str());

    state.mqtt_client_info.client_id = client_id.c_str();
    state.mqtt_client_info.keep_alive = MQTT_KEEP_ALIVE_S; // Keep alive in sec
#if defined(MQTT_USERNAME) && defined(MQTT_PASSWORD)
    state.mqtt_client_info.client_user = MQTT_USERNAME;
    state.mqtt_client_info.client_pass = MQTT_PASSWORD;
#else
    state.mqtt_client_info.client_user = nullptr;
    state.mqtt_client_info.client_pass = nullptr;
#endif
    static char will_topic[MQTT_TOPIC_LEN];
    strncpy(will_topic, full_topic_str(&state, MQTT_WILL_TOPIC).c_str(), sizeof(will_topic));
    state.mqtt_client_info.will_topic = will_topic;
    state.mqtt_client_info.will_msg = MQTT_WILL_MSG;
    state.mqtt_client_info.will_qos = MQTT_WILL_QOS;
    state.mqtt_client_info.will_retain = true;
#if LWIP_ALTCP && LWIP_ALTCP_TLS
    // TLS enabled
#ifdef MQTT_CERT_INC
    static const uint8_t ca_cert[] = TLS_ROOT_CERT;
    static const uint8_t client_key[] = TLS_CLIENT_KEY;
    static const uint8_t client_cert[] = TLS_CLIENT_CERT;
    // This confirms the indentity of the server and the client
    state.mqtt_client_info.tls_config = altcp_tls_create_config_client_2wayauth(ca_cert, sizeof(ca_cert),
            client_key, sizeof(client_key), NULL, 0, client_cert, sizeof(client_cert));
#if ALTCP_MBEDTLS_AUTHMODE != MBEDTLS_SSL_VERIFY_REQUIRED
    WARN_printf("Warning: tls without verification is insecure\n");
#endif
#else
    state->client_info.tls_config = altcp_tls_create_config_client(NULL, 0);
    WARN_printf("Warning: tls without a certificate is insecure\n");
#endif
#endif

    async_context_add_at_time_worker_in_ms(cyw43_arch_async_context(), &memory_worker, 0);

    cyw43_arch_enable_sta_mode();
    const auto wifi_connect_result = cyw43_arch_wifi_connect_timeout_ms(WIFI_SSID,
        WIFI_PASSWORD,
        CYW43_AUTH_WPA2_AES_PSK,
        30000);
    switch (wifi_connect_result) {
        case 0:
            break;
        case PICO_ERROR_TIMEOUT:
            panic("Failed to connect to wifi: timeout");
        case PICO_ERROR_BADAUTH:
            panic("Failed to connect to wifi: bad auth");   
        case PICO_ERROR_GENERIC:
            panic("Failed to connect to wifi: generic error");
        default:
            panic("Failed to connect to wifi: %d", wifi_connect_result);
    }
    INFO_printf("\nConnected to Wifi\n");

    // We are not in a callback so locking is needed when calling lwip
    // Make a DNS request for the MQTT server IP address
    cyw43_arch_lwip_begin();
    const auto err = dns_gethostbyname(MQTT_SERVER, &state.mqtt_server_address, dns_found, &state);
    cyw43_arch_lwip_end();

    if (err == ERR_OK) {
        // We have the address, just start the client
        start_client(&state);
    } else if (err != ERR_INPROGRESS) { // ERR_INPROGRESS means expect a callback
        panic("dns request failed");
    }

    control_led(&state, false); // ensure MQTT reflects initial state of the LED

    while (!state.connect_done || mqtt_client_is_connected(state.mqtt_client_inst)) {
        cyw43_arch_poll();  // Do we beed this I thought we were usingthe background version of lwip? 
        // Yes we do, at least for now, to handle wifi events and mqtt timeouts.
        // We could move to a more event driven approach in the future where we only call this 
        // when we have work to do, but for now this is simpler.
        cyw43_arch_wait_for_work_until(make_timeout_time_ms(10000));
    }

    INFO_printf("mqtt client exiting\n");
    return 0;
}
