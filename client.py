import asyncio
from base64 import b64encode
import json
import wave
from hashlib import md5
import argparse
import websockets

class AudioWave:
    def __init__(self,name,chunk_size):
        self.wave = wave.open(name)

        sr, ch, sw = self.wave.getframerate(), self.wave.getnchannels(), self.wave.getsampwidth()
        if (sr,ch,sw) != (16000,1,2):
            raise SystemExit(f"WAV inválido ({sr} Hz, {ch} canal(is), {sw*8} bit). ")

        self.frames_per_chunk = int(sr*chunk_size/1000)
        
    def __iter__(self):
        self.wave.rewind()
        return self

    def __next__(self):
        while True:
            data = self.wave.readframes(self.frames_per_chunk)
            if not data:
                self.wave.close()
                raise StopIteration
            return data

    def close(self):
        self.wave.close()

async def send_frame(url,frames,frame_size):
    async with websockets.connect(url) as ws:
        msg = await ws.recv()
        for i,frame in enumerate(frames):
            msg = json.dumps(frame)
            try:	
                await ws.send(msg)
                print(f"Send chunk: {i} hash:{frame['hash_frame']}")
                await asyncio.sleep( frame_size / 1000)
            except Exception as e:
                print(e)

if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("wav_file")
    p.add_argument("--url",default="ws://localhost:8000/send")
    p.add_argument("--chunk-ms",type=int,default=500)
    args = p.parse_args()
    
    wave = AudioWave(args.wav_file,args.chunk_ms)
    print("Audio Carregado.")

    frames = []
    print("Processando Audio...")
    for frame in wave:
        hash_frame = md5(frame).hexdigest()
        frames.append({"hash_frame":hash_frame,"data":b64encode(frame).decode("ascii")})
    
    print("Connectando Socket")
    asyncio.run(send_frame(args.url,frames,args.chunk_ms))
    
    wave.close()

