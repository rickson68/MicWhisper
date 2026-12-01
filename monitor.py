
import curses
import threading
import queue
import json
import time 
import argparse


from urllib.parse import urlencode
from websocket import (
    WebSocketApp,
    WebSocketConnectionClosedException
)


SERVER_URL = "ws://localhost:8000/ws/get"


class WSClient:

    def __init__(self, url):

        self.url = url

        self.messages = queue.Queue()

        self.last_event_id = None

        self.running = True
        self.connection_status = "DISCONNECTED"

        self.ws = None

    def build_url(self):

        params = {}

        if self.last_event_id is not None:
            params["after"] = self.last_event_id

        if params:
            return f"{self.url}?{urlencode(params)}"

        return self.url

    # --------------------------------------------------
    # WebSocket callbacks
    # --------------------------------------------------

    def on_open(self, ws):

        self.connection_status = "CONNECTED"

        self.messages.put({
            "event": "connection",
            "data": "WebSocket conectado"
        })

    def on_message(self, ws, raw_message):

        try:
            msg = json.loads(raw_message)

        except json.JSONDecodeError:
            return

        event = msg.get("event")
        data = msg.get("data", {})

        # Atualiza o último segmento confirmado
        if event == "segment":

            event_id = msg.get("id")

            if event_id is not None:
                self.last_event_id = int(event_id)

        # Heartbeat não precisa ser exibido
        if event == "ping":
            return

        self.messages.put({
            "event": event,
            "id": msg.get("id"),
            "data": data
        })

    def on_error(self, ws, error):

        self.messages.put({
            "event": "error",
            "data": str(error)
        })

    def on_close(self, ws, close_status_code, close_msg):

        self.connection_status = "DISCONNECTED"

        self.messages.put({
            "event": "connection",
            "data": "WebSocket desconectado"
        })

    # --------------------------------------------------
    # Connection loop
    # --------------------------------------------------

    def run(self):

        while self.running:

            self.ws = WebSocketApp(
                self.build_url(),
                on_open=self.on_open,
                on_message=self.on_message,
                on_error=self.on_error,
                on_close=self.on_close
            )

            try:

                self.ws.run_forever(
                    ping_interval=0
                )

            except Exception as error:

                self.messages.put({
                    "event": "error",
                    "data": str(error)
                })

            if self.running:
                time.sleep(2)

    def stop(self):

        self.running = False

        if self.ws:
            self.ws.close()


class TerminalUI:

    def __init__(self, stdscr, client):

        self.stdscr = stdscr
        self.client = client

        self.segments = []

        self.partial = None

        self.mic_connected = False
        self.session = 0

        self.scroll = 0
        self.follow = True

        self.errors = []

        self.hidden_before = 0

    # --------------------------------------------------
    # Process incoming messages
    # --------------------------------------------------

    def process_messages(self):

        while True:

            try:
                msg = self.client.messages.get_nowait()

            except queue.Empty:
                break

            event = msg["event"]
            data = msg["data"]

            if event == "segment":

                self.segments.append(data)

            elif event == "partial":

                self.partial = data if data["text"] else None

            elif event == "status":

                self.mic_connected = data["mic_connected"]
                self.session = data["session"]

                if not self.mic_connected:
                    self.partial = None

            elif event == "error":

                self.errors.append(data)

                self.errors = self.errors[-5:]

    # --------------------------------------------------
    # Drawing
    # --------------------------------------------------

    
    
    def draw(self):

        stdscr = self.stdscr
        stdscr.erase()

        height, width = stdscr.getmaxyx()

        if height < 6 or width < 20:
            stdscr.addstr(0, 0, "Terminal muito pequeno")
            stdscr.refresh()
            return

        # Header
        stdscr.addnstr(
            0, 0,
            " MIC-WHISPER ",
            width - 1,
            curses.A_BOLD | curses.A_REVERSE
        )

        status = "MIC ON" if self.mic_connected else "MIC OFF"

        stdscr.addnstr(
            1, 0,
            f"{status} | WS: {self.client.connection_status}",
            width - 1,
            curses.A_DIM
        )

        stdscr.hline(2, 0, curses.ACS_HLINE, width)

        content_height = height - 4
        content_width = width - 4

        # Concatena os segmentos confirmados
        text = " ".join(
            segment.get("text", "").strip()
            for segment in self.segments[self.hidden_before:]
            if segment.get("text", "").strip()
        )

        # Acrescenta a hipótese atual
        if self.partial:
            partial_text = self.partial.get("text", "").strip()

            if partial_text:
                text += " " + partial_text

        # Quebra somente no limite horizontal da tela
        lines = []

        for paragraph in text.split("\n"):

            current_line = ""

            for word in paragraph.split():

                candidate = (
                    current_line + " " + word
                    if current_line else word
                )

                if len(candidate) > content_width:

                    if current_line:
                        lines.append(current_line)

                    current_line = word

                else:
                    current_line = candidate

            lines.append(current_line)

        # Scroll
        max_scroll = max(0, len(lines) - content_height)

        if self.follow:
            self.scroll = max_scroll

        self.scroll = max(0, min(self.scroll, max_scroll))

        visible_lines = lines[
            self.scroll:self.scroll + content_height
        ]

        for i, line in enumerate(visible_lines):

            stdscr.addnstr(
                i + 3,
                2,
                line,
                content_width
            )

        stdscr.refresh()



    # --------------------------------------------------
    # Keyboard
    # --------------------------------------------------

    
    def handle_input(self):

        key = self.stdscr.getch()

        if key in (ord("q"), ord("Q")):

            self.client.stop()
            return False

        elif key == curses.KEY_UP:

            self.follow = False
            self.scroll = max(0, self.scroll - 1)

        elif key == curses.KEY_DOWN:

            self.follow = False
            self.scroll += 1

        elif key in (ord("g"), ord("G")):

            self.follow = True

        elif key == ord("p"):

            self.hidden_before = len(self.segments)
            self.partial = None
            self.scroll = 0
            self.follow = True

        elif key == ord("w"):

            self.hidden_before = 0
            self.scroll = 0
            self.follow = True

        return True


    # --------------------------------------------------
    # Main UI loop
    # --------------------------------------------------

    def run(self):

        curses.curs_set(0)
        self.stdscr.nodelay(True)

        while self.client.running:

            self.process_messages()

            self.draw()

            if not self.handle_input():
                break

            time.sleep(0.05)

def main():

    parser = argparse.ArgumentParser(
        description="Mic-Whisper WebSocket TUI Client"
    )

    parser.add_argument(
        "url",
        nargs="?",
        default="ws://localhost:8000/ws/get",
        help="WebSocket server URL"
    )

    args = parser.parse_args()

    client = WSClient(args.url)

    worker = threading.Thread(
        target=client.run,
        daemon=True
    )

    worker.start()

    try:
        curses.wrapper(
            lambda stdscr: TerminalUI(stdscr, client).run()
        )

    finally:
        client.stop()


if __name__ == "__main__":
    main()
