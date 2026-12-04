var WEATHER_INTERVAL_MS = 30 * 60 * 1000;

var ICONS = {
  clear: 0, partly: 1, cloud: 2, rain: 3, snow: 4, thunder: 5, fog: 6
};

function iconForCode(code) {
  if (code === 0) return ICONS.clear;
  if (code <= 2) return ICONS.partly;
  if (code === 3) return ICONS.cloud;
  if (code === 45 || code === 48) return ICONS.fog;
  if (code >= 51 && code <= 67) return ICONS.rain;
  if (code >= 71 && code <= 77) return ICONS.snow;
  if (code >= 80 && code <= 82) return ICONS.rain;
  if (code >= 85 && code <= 86) return ICONS.snow;
  if (code >= 95) return ICONS.thunder;
  return ICONS.cloud;
}

function fetchWeather(lat, lon) {
  var url = 'https://api.open-meteo.com/v1/forecast' +
    '?latitude=' + lat + '&longitude=' + lon +
    '&current=temperature_2m,weather_code' +
    '&daily=temperature_2m_max,temperature_2m_min' +
    '&forecast_days=1&timezone=auto' +
    '&temperature_unit=fahrenheit';

  var xhr = new XMLHttpRequest();
  xhr.onload = function() {
    try {
      var data = JSON.parse(xhr.responseText);
      var msg = {
        WeatherTemp: Math.round(data.current.temperature_2m),
        WeatherHi: Math.round(data.daily.temperature_2m_max[0]),
        WeatherLo: Math.round(data.daily.temperature_2m_min[0]),
        WeatherIcon: iconForCode(data.current.weather_code)
      };
      Pebble.sendAppMessage(msg, null, function(e) {
        console.log('weather send failed');
      });
    } catch (e) {
      console.log('weather parse error: ' + e);
    }
  };
  xhr.onerror = function() { console.log('weather request failed'); };
  xhr.open('GET', url);
  xhr.send();
}

function updateWeather() {
  navigator.geolocation.getCurrentPosition(function(pos) {
    fetchWeather(pos.coords.latitude.toFixed(3), pos.coords.longitude.toFixed(3));
  }, function(err) {
    console.log('geolocation error: ' + err.message);
  }, { timeout: 15000, maximumAge: 10 * 60 * 1000 });
}

Pebble.addEventListener('ready', function() {
  updateWeather();
  setInterval(updateWeather, WEATHER_INTERVAL_MS);
});
