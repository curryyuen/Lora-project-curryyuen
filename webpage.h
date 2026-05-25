#ifndef WEBPAGE_H
#define WEBPAGE_H

const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>LoRa Mesh Node</title>
  <style>
    body { font-family: Arial; margin: 10px; }
    .section { margin-bottom: 20px; }
    input, select, button { font-size: 1em; padding: 5px; margin: 5px; }
    #inbox { border:1px solid #aaa; height:200px; overflow-y:scroll; padding:5px; background:#f9f9f9; }
    .status { color: green; }
  </style>
</head>
<body>
  <h1>LoRa Mesh Node <span id="addrDisplay"></span></h1>

  <div class="section">
    <h2>Send Message</h2>
    <label>To (0=all):</label>
    <input type="number" id="dst" min="0" max="254" value="0" style="width:60px">
    <br>
    <input type="text" id="msg" placeholder="Type your message" size="30">
    <button onclick="sendMsg()">Send</button>
    <p id="sendStatus"></p>
  </div>

  <div class="section">
    <h2>Inbox</h2>
    <div id="inbox"></div>
  </div>

  <div class="section">
    <h2>Settings</h2>
    <label>My Address (1-254):</label>
    <input type="number" id="newAddr" min="1" max="254" value="">
    <button onclick="changeAddr()">Change</button>
    <span id="addrStatus"></span><br>
    <label>Retry interval (ms):</label>
    <input type="number" id="retryInt" min="500" max="10000" value="">
    <button onclick="changeRetry()">Set</button><br>
    <label>Max retries:</label>
    <input type="number" id="maxRetries" min="1" max="20" value="">
    <button onclick="changeMaxRetries()">Set</button>
  </div>

  <script>
    var gateway = `ws://${window.location.hostname}/ws`;
    var websocket;
    function initWebSocket() {
      websocket = new WebSocket(gateway);
      websocket.onmessage = function(event) {
        var data = event.data;
        if (data.startsWith("MSG:")) {
          var msg = data.substring(4);
          var inbox = document.getElementById('inbox');
          inbox.innerHTML += "<div>" + msg + "</div>";
          inbox.scrollTop = inbox.scrollHeight;
        } else if (data.startsWith("ACK:")) {
          document.getElementById('sendStatus').innerHTML = "Delivered ✓";
        } else if (data.startsWith("FAIL:")) {
          document.getElementById('sendStatus').innerHTML = "Failed after max retries";
        } else if (data.startsWith("CONFLICT:")) {
          document.getElementById('addrStatus').innerHTML = "Address in use! Pick another.";
        } else if (data.startsWith("ADDR:")) {
          document.getElementById('addrDisplay').innerText = data.substring(5);
        }
      };
    }
    function sendMsg() {
      var dst = document.getElementById('dst').value;
      var msg = document.getElementById('msg').value;
      if (msg == "") return;
      websocket.send("SEND:" + dst + ":" + msg);
      document.getElementById('sendStatus').innerHTML = "Sending...";
      document.getElementById('msg').value = "";
    }
    function changeAddr() {
      var addr = document.getElementById('newAddr').value;
      websocket.send("SETADDR:" + addr);
      document.getElementById('addrStatus').innerHTML = "Checking...";
    }
    function changeRetry() {
      var val = document.getElementById('retryInt').value;
      websocket.send("SETRETRY:" + val);
      alert("Retry interval updated.");
    }
    function changeMaxRetries() {
      var val = document.getElementById('maxRetries').value;
      websocket.send("SETMAXRET:" + val);
      alert("Max retries updated.");
    }
    window.onload = function() {
      initWebSocket();
      setTimeout(() => {
        websocket.send("GETSETTINGS");
      }, 500);
    };
  </script>
</body>
</html>
)rawliteral";

#endif