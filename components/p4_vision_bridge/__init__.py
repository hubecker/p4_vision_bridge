import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import binary_sensor
from esphome.const import CONF_ID, CONF_URL, DEVICE_CLASS_MOTION

DEPENDENCIES = ["network", "time"]
AUTO_LOAD = ["video_renderer", "binary_sensor"]

p4_vb_ns = cg.esphome_ns.namespace("p4_vision_bridge")
P4VisionBridge = p4_vb_ns.class_("P4VisionBridge", cg.Component)

p4_renderer_ns = cg.esphome_ns.namespace("p4_video_renderer")
P4VideoRenderer = p4_renderer_ns.class_("P4VideoRenderer", cg.Component)

CONF_RENDERER_ID = "renderer_id"
CONF_ONVIF_HOST = "onvif_host"
CONF_ONVIF_PORT = "onvif_port"
CONF_ONVIF_USER = "onvif_user"
CONF_ONVIF_PASS = "onvif_password"
CONF_ONVIF_PROFILE = "onvif_profile_index"
CONF_ENABLE_RESTREAM = "enable_restream"
CONF_RESTREAM_PORT = "restream_port"
CONF_RESTREAM_PATH = "restream_path"
CONF_DETECTION_INTERVAL = "detection_interval_ms"
CONF_SCORE_THRESHOLD = "score_threshold"
CONF_PERSON_DETECTED = "person_detected"
CONF_FACE_DETECTED = "face_detected"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(P4VisionBridge),
        cv.Optional(CONF_URL, default=""): cv.string,
        cv.Optional(CONF_ONVIF_HOST, default=""): cv.string,
        cv.Optional(CONF_ONVIF_PORT, default=80): cv.port,
        cv.Optional(CONF_ONVIF_USER, default=""): cv.string,
        cv.Optional(CONF_ONVIF_PASS, default=""): cv.string,
        cv.Optional(CONF_ONVIF_PROFILE, default=1): cv.positive_int,
        cv.Required(CONF_RENDERER_ID): cv.use_id(P4VideoRenderer),
        cv.Optional(CONF_ENABLE_RESTREAM, default=True): cv.boolean,
        cv.Optional(CONF_RESTREAM_PORT, default=8554): cv.port,
        cv.Optional(CONF_RESTREAM_PATH, default="/live"): cv.string,
        cv.Optional(CONF_DETECTION_INTERVAL, default=500): cv.positive_int,
        cv.Optional(CONF_SCORE_THRESHOLD, default=0.55): cv.float_range(min=0.1, max=0.99),
        cv.Optional(CONF_PERSON_DETECTED): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_MOTION
        ),
        cv.Optional(CONF_FACE_DETECTED): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_MOTION
        ),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    renderer = await cg.get_variable(config[CONF_RENDERER_ID])
    cg.add(var.set_renderer(renderer))
    cg.add(var.set_url(config[CONF_URL]))

    if config[CONF_ONVIF_HOST]:
        cg.add(
            var.set_onvif(
                config[CONF_ONVIF_HOST],
                config[CONF_ONVIF_PORT],
                config[CONF_ONVIF_USER],
                config[CONF_ONVIF_PASS],
                config[CONF_ONVIF_PROFILE],
            )
        )

    cg.add(
        var.set_restream(
            config[CONF_ENABLE_RESTREAM],
            config[CONF_RESTREAM_PORT],
            config[CONF_RESTREAM_PATH],
        )
    )
    cg.add(var.set_detection_params(config[CONF_DETECTION_INTERVAL], config[CONF_SCORE_THRESHOLD]))

    if CONF_PERSON_DETECTED in config:
        sens = await binary_sensor.new_binary_sensor(config[CONF_PERSON_DETECTED])
        cg.add(var.set_person_sensor(sens))

    if CONF_FACE_DETECTED in config:
        sens = await binary_sensor.new_binary_sensor(config[CONF_FACE_DETECTED])
        cg.add(var.set_face_sensor(sens))
