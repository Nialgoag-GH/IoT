#!/usr/bin/env python3
"""Receive OV7670 VGA frames over USB and show them in a local browser."""

import argparse
import glob
import json
import os
import select
import struct
import termios
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


MAGIC = b"OVF1"
WIDTH = 640
HEIGHT = 480
PIXEL_COUNT = WIDTH * HEIGHT
FRAME_HEADER = struct.Struct("<4sBHHI")
ROW_HEADER = struct.Struct("<HBH")
DEVICE_ERRORS = {
    1: "La OV7670 no está lista; revisa SCCB y la configuración.",
    2: "Timeout esperando VSYNC.",
    3: "Timeout esperando HREF.",
    4: "Timeout esperando PCLK.",
}

PAGE = """<!doctype html>
<html lang="es">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OV7670 VGA</title>
<style>
body{font:16px sans-serif;text-align:center;background:#202124;color:#eee}
img{width:min(95vw,1280px);height:auto;background:#111;border:1px solid #888}
</style>
<h1>OV7670 — VGA 640×480</h1>
<p id="estado">Esperando fotograma...</p>
<img id="imagen" alt="Captura de la cámara">
<script>
const imagen=document.getElementById('imagen'), estado=document.getElementById('estado');
let version=-1;
async function actualizar(){
  try{
    const r=await fetch('/status',{cache:'no-store'}), s=await r.json();
    estado.textContent=s.message;
    if(s.version>0 && s.version!==version){
      version=s.version;
      imagen.src='/frame?v='+version;
    }
  }catch(e){estado.textContent='Esperando la aplicación local...';}
  setTimeout(actualizar,300);
}
actualizar();
</script>
"""


class ProtocolError(RuntimeError):
    pass


class SerialReader:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        settings = termios.tcgetattr(self.fd)
        settings[0] = 0
        settings[1] = 0
        settings[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        settings[3] = 0
        settings[4] = termios.B115200
        settings[5] = termios.B115200
        settings[6][termios.VMIN] = 0
        settings[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, settings)
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        self.pending = bytearray()

    def close(self):
        os.close(self.fd)

    def write_all(self, data):
        offset = 0
        while offset < len(data):
            try:
                offset += os.write(self.fd, data[offset:])
            except BlockingIOError:
                select.select([], [self.fd], [], 1.0)

    def read_exact(self, size, timeout):
        deadline = time.monotonic() + timeout
        while len(self.pending) < size:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"Timeout leyendo {size} bytes del Arduino.")
            readable, _, _ = select.select([self.fd], [], [], remaining)
            if not readable:
                continue
            try:
                chunk = os.read(self.fd, max(4096, size - len(self.pending)))
            except BlockingIOError:
                continue
            if chunk:
                self.pending.extend(chunk)
        result = bytes(self.pending[:size])
        del self.pending[:size]
        return result

    def find_frame_header(self, timeout=30.0):
        deadline = time.monotonic() + timeout
        window = bytearray()
        while time.monotonic() < deadline:
            byte = self.read_exact(1, deadline - time.monotonic())
            window.extend(byte)
            if len(window) > len(MAGIC):
                del window[0]
            if bytes(window) == MAGIC:
                rest = self.read_exact(FRAME_HEADER.size - len(MAGIC),
                                       max(0.1, deadline - time.monotonic()))
                return FRAME_HEADER.unpack(MAGIC + rest)
        raise TimeoutError("No llegó la cabecera de imagen OVF1.")

    def request_frame(self):
        self.write_all(b"C")
        _, status, width, height, payload_size = self.find_frame_header()
        if status:
            raise ProtocolError(DEVICE_ERRORS.get(status, f"Error Arduino {status}."))
        if width != WIDTH or height != HEIGHT or payload_size != PIXEL_COUNT:
            raise ProtocolError(
                f"Formato inesperado: {width}x{height}, {payload_size} bytes."
            )

        frame = bytearray(payload_size)
        for row in range(height):
            row_index, row_status, captured_bytes = ROW_HEADER.unpack(
                self.read_exact(ROW_HEADER.size, 10.0)
            )
            if row_status:
                details = f" tras {captured_bytes}/{width * 2} ciclos de datos."
                raise ProtocolError(
                    DEVICE_ERRORS.get(
                        row_status, f"Error Arduino {row_status} en fila {row}."
                    ) + details
                )
            if row_index != row:
                raise ProtocolError(f"Fila fuera de secuencia: esperaba {row}, llegó {row_index}.")
            if captured_bytes != width * 2:
                raise ProtocolError(
                    f"Fila {row}: llegaron {captured_bytes} bytes de sensor; "
                    f"se esperaban {width * 2}."
                )
            start = row * width
            frame[start:start + width] = self.read_exact(width, 10.0)
        return bytes(frame)


def stretch_contrast(frame):
    histogram = [0] * 256
    for value in frame:
        histogram[value] += 1

    low_target = len(frame) // 100
    high_target = len(frame) * 99 // 100
    cumulative = 0
    low = 0
    high = 255
    for value, count in enumerate(histogram):
        cumulative += count
        if cumulative > low_target:
            low = value
            break
    cumulative = 0
    for value, count in enumerate(histogram):
        cumulative += count
        if cumulative > high_target:
            high = value
            break

    if high <= low:
        low = min(frame)
        high = max(frame)
    if high <= low:
        return frame, low, high

    span = high - low
    enhanced = bytes(
        0 if value <= low else 255 if value >= high
        else (value - low) * 255 // span
        for value in frame
    )
    return enhanced, low, high


def make_bmp(frame, width=WIDTH, height=HEIGHT):
    row_size = (width + 3) & ~3
    image_size = row_size * height
    pixel_offset = 14 + 40 + 256 * 4
    file_size = pixel_offset + image_size
    file_header = struct.pack("<2sIHHI", b"BM", file_size, 0, 0, pixel_offset)
    dib_header = struct.pack(
        "<IiiHHIIiiII",
        40, width, -height, 1, 8, 0, image_size, 2835, 2835, 256, 256,
    )
    palette = b"".join(bytes((i, i, i, 0)) for i in range(256))
    if row_size == width:
        pixels = frame
    else:
        padding = bytes(row_size - width)
        pixels = b"".join(
            frame[y * width:(y + 1) * width] + padding
            for y in range(height)
        )
    return file_header + dib_header + palette + pixels


class Camera:
    def __init__(self, port):
        self.serial = SerialReader(port)
        self.lock = threading.Lock()
        self.stop_event = threading.Event()
        self.bmp = None
        self.message = "Iniciando Arduino..."
        self.version = 0

    def snapshot(self):
        with self.lock:
            return self.bmp, self.message, self.version

    def run(self):
        time.sleep(3.0)
        while not self.stop_event.is_set():
            started = time.monotonic()
            try:
                with self.lock:
                    self.message = "Capturando VGA 640×480..."
                frame = self.serial.request_frame()
                enhanced, low, high = stretch_contrast(frame)
                bmp = make_bmp(enhanced)
                elapsed = time.monotonic() - started
                mean = sum(frame) / len(frame)
                nonzero = sum(value != 0 for value in frame)
                with self.lock:
                    self.bmp = bmp
                    self.version += 1
                    self.message = (
                        f"VGA 640×480 · min {min(frame)} · max {max(frame)} · "
                        f"media {mean:.1f} · no cero {nonzero}/{len(frame)} · "
                        f"contraste {low}–{high} · "
                        f"{elapsed:.1f} s/fotograma"
                    )
                print(self.message, flush=True)
            except (OSError, ProtocolError, TimeoutError) as error:
                with self.lock:
                    self.message = f"Captura fallida: {error}"
                print(self.message, flush=True)
                self.serial.pending.clear()
                self.stop_event.wait(1.0)

    def close(self):
        self.stop_event.set()
        self.serial.close()


def crear_manejador(camera):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            path = urlsplit(self.path).path
            bmp, message, version = camera.snapshot()

            if path == "/":
                body = PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
            elif path == "/status":
                body = json.dumps(
                    {"message": message, "version": version},
                    ensure_ascii=False,
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
            elif path == "/frame" and bmp is not None:
                self.send_response(200)
                self.send_header("Content-Type", "image/bmp")
                self.send_header("Content-Length", str(len(bmp)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(bmp)
            else:
                body = b"Frame not ready"
                self.send_response(503)
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        def log_message(self, _format, *_args):
            return

    return Handler


def seleccionar_puerto(argumento):
    if argumento:
        return argumento
    puertos = sorted(glob.glob("/dev/ttyACM*") + glob.glob("/dev/ttyUSB*"))
    if len(puertos) != 1:
        raise SystemExit(
            "Indica el puerto con --port (por ejemplo /dev/ttyACM0); "
            f"detectados: {', '.join(puertos) or 'ninguno'}."
        )
    return puertos[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="Puerto USB del Arduino, p. ej. /dev/ttyACM0")
    parser.add_argument("--web-port", type=int, default=8765)
    parser.add_argument("--no-browser", action="store_true")
    args = parser.parse_args()

    port = seleccionar_puerto(args.port)
    camera = Camera(port)
    server = ThreadingHTTPServer(
        ("127.0.0.1", args.web_port),
        crear_manejador(camera),
    )
    worker = threading.Thread(target=camera.run, daemon=True)
    worker.start()

    url = f"http://127.0.0.1:{args.web_port}"
    print(f"Arduino en {port}; visor local: {url}", flush=True)
    if not args.no_browser:
        webbrowser.open(url)

    try:
        server.serve_forever(poll_interval=0.25)
    except KeyboardInterrupt:
        pass
    finally:
        camera.close()
        server.server_close()


if __name__ == "__main__":
    main()
