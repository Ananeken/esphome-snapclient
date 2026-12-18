from esphome import pins
import esphome.codegen as cg
from esphome.components import speaker
from esphome.components.esp32 import (
    add_idf_component,
    add_idf_sdkconfig_option,
    include_builtin_idf_component,
)
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_NAME, CONF_PORT, CONF_SPEAKER
from esphome.core import CORE

CODEOWNERS = ["@luar123"]
DEPENDENCIES = ["esp32", "speaker"]

CONF_HOSTNAME = "hostname"
CONF_MUTE_PIN = "mute_pin"
CONF_WEBSERVER_PORT = "webserver_port"

SNAPCLIENT_GIT_VERSION = "1adc5245012160c3c4eb312c962c7dc18b17231e"

snapclient_ns = cg.esphome_ns.namespace("snapclient")
SnapClientComponent = snapclient_ns.class_("SnapClientComponent", cg.Component)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(SnapClientComponent),
            cv.Required(CONF_SPEAKER): cv.use_id(speaker.Speaker),
            cv.Optional(CONF_NAME): cv.string,
            cv.Optional(CONF_HOSTNAME, default=0): cv.domain,
            cv.Optional(CONF_PORT, default=1704): cv.port,
            cv.Optional(CONF_MUTE_PIN): pins.gpio_output_pin_schema,
            cv.Optional(CONF_WEBSERVER_PORT): cv.port,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.require_framework_version(esp_idf=cv.Version(5, 1, 1)),
)


async def to_code(config):
    # driver/gptimer.h: ESPHome 2026.12 исключает esp_driver_gptimer по умолчанию
    include_builtin_idf_component("esp_driver_gptimer")
    add_idf_component(name="espressif/cjson", ref="*")
    add_idf_component(name="espressif/esp-dsp", ref=">1.5.0")
    add_idf_component(name="espressif/mdns", ref=">1.2.3")
    add_idf_component(
        name="libbuffer",
        ref=SNAPCLIENT_GIT_VERSION,
        repo="https://github.com/CarlosDerSeher/snapclient.git",
        path="components/libbuffer",
    )
    add_idf_component(
        name="libmedian",
        ref=SNAPCLIENT_GIT_VERSION,
        repo="https://github.com/CarlosDerSeher/snapclient.git",
        path="components/libmedian",
    )
    add_idf_component(
        name="opus",
        ref=SNAPCLIENT_GIT_VERSION,
        repo="https://github.com/CarlosDerSeher/snapclient.git",
        path="components/opus",
    )
    add_idf_component(
        name="flac",
        ref=SNAPCLIENT_GIT_VERSION,
        repo="https://github.com/CarlosDerSeher/snapclient.git",
        path="components/flac",
    )
    add_idf_component(
        name="dsp_processor",
        ref=SNAPCLIENT_GIT_VERSION,
        repo="https://github.com/CarlosDerSeher/snapclient.git",
        path="components/dsp_processor",
    )
    if CONF_WEBSERVER_PORT in config:
        cg.add_build_flag(f"-DCONFIG_WEB_PORT={config[CONF_WEBSERVER_PORT]}")
        add_idf_component(
            name="ui_http_server",
            ref=SNAPCLIENT_GIT_VERSION,
            repo="https://github.com/CarlosDerSeher/snapclient.git",
            path="components/ui_http_server",
        )
    add_idf_sdkconfig_option("CONFIG_USE_DSP_PROCESSOR", True)
    add_idf_sdkconfig_option("CONFIG_SNAPCLIENT_DSP_FLOW_STEREO", True)
    add_idf_sdkconfig_option("CONFIG_SNAPCLIENT_USE_SOFT_VOL", True)

    if CONF_NAME not in config:
        config[CONF_NAME] = CORE.name or ""
    if config[CONF_HOSTNAME] == 0:
        cg.add_build_flag("-DCONFIG_SNAPCLIENT_USE_MDNS=1")
    else:
        cg.add_build_flag("-DCONFIG_SNAPCLIENT_USE_MDNS=0")

    cg.add_build_flag("-DCONFIG_USE_SAMPLE_INSERTION=1")
    cg.add_build_flag("-Wno-error=incompatible-pointer-types")

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    spkr = await cg.get_variable(config[CONF_SPEAKER])
    cg.add(var.set_speaker(spkr))

    cg.add(var.set_config(config[CONF_NAME], config[CONF_HOSTNAME], config[CONF_PORT]))
    if CONF_MUTE_PIN in config:
        pin = await cg.gpio_pin_expression(config[CONF_MUTE_PIN])
        cg.add(var.set_mute_pin(pin))

