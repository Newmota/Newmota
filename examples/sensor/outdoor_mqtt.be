#################################################################################
# Outdoor sensor from MQTT
#
# Publishes the values of another device's JSON message as a sensor of this one, so
# they show on the Home page with history, in SENSOR, Home Assistant and Matter.
# The message on TOPIC: {"temperature":7.4,"humidity":81}
# Without a new message the values disappear after an hour.
#################################################################################
import json
import mqtt
import sensor

class Outdoor
  static TOPIC = "weather/outdoor"
  var sensor

  def init()
    self.sensor = sensor.add("Outdoor",
      {"Temperature": sensor.TEMPERATURE, "Humidity": sensor.HUMIDITY})
    mqtt.subscribe(self.TOPIC, / topic, idx, data -> self.update(data))
  end

  def update(data)
    var v = json.load(data)
    if v == nil return end
    self.sensor.set({"Temperature": v.find("temperature"), "Humidity": v.find("humidity")})
    return true
  end

  # An extension is stopped with this; its sensor would stay otherwise.
  def unload()
    mqtt.unsubscribe(self.TOPIC)
    self.sensor.remove()
  end
end

outdoor = Outdoor()
