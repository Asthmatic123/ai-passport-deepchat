#!/usr/bin/env python3
# firmware/tools/stream_server_zlib.py —— 320x240@30fps 条带 zlib 推流端
# 用法: python3 stream_server_zlib.py <板IP> [--src 视频文件/摄像头/直播源] [--fps 30]
#   无 --src 时用 ffmpeg testsrc2 测试图(彩条动态)作演示
# 协议: [0xA5 0x5A][w:320 u16le][h:240 u16le][u8 nstripes=20] 后逐条带 [u16le len][len B zlib]
#   len=0 该条带未变跳过;len>0 压缩载荷(zlib level 6 带 zlib 头,板端 tinfl ZLIB_HEADER 解)
import socket, sys, subprocess, threading, time, zlib, argparse, queue

W, H, SROWS, STRIPES = 240, 320, 16, 20

def encode_frame(frame: bytes, prev):
    out = bytearray()
    out += b'\xA5\x5A' + W.to_bytes(2, 'little') + H.to_bytes(2, 'little') + bytes([STRIPES])
    changed = 0
    stride = W * SROWS
    for i in range(STRIPES):
        seg = frame[i*stride:(i+1)*stride]
        if prev is not None and bytes(prev[i*stride:(i+1)*stride]) == seg:
            out += (0).to_bytes(2, 'little')
            continue
        cmpd = zlib.compress(seg, 6)
        out += len(cmpd).to_bytes(2, 'little') + cmpd
        if prev is not None:
            prev[i*stride:(i+1)*stride] = seg
        changed += 1
    return bytes(out), changed

def grab_frames(src, fps, q, stop):
    fsize = W * H
    cmd = ['ffmpeg', '-hide_banner', '-loglevel', 'error']
    if src:
        # 竖构图源:等比缩进 240x320 居中补黑边;横构图源加 --rotate 先转正
        vf = []
        if args_rotate == 'cw':
            vf.append('transpose=1')
        elif args_rotate == 'ccw':
            vf.append('transpose=2')
        vf.append(f'scale={W}:{H}:force_original_aspect_ratio=decrease')
        vf.append(f'pad={W}:{H}:(ow-iw)/2:(oh-ih)/2')
        vf.append(f'fps={fps}')
        cmd += ['-re', '-stream_loop', '-1', '-i', src, '-vf', ','.join(vf), '-f', 'rawvideo', '-pix_fmt', 'rgb8', '-']
    else:
        # 测试图直出 240x320 竖构图
        cmd += ['-f', 'lavfi', '-i', f'testsrc2=size={W}x{H}:rate={fps}',
                '-f', 'rawvideo', '-pix_fmt', 'rgb8', '-']
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, bufsize=fsize * 4)
    buf = b''
    while not stop.is_set():
        chunk = p.stdout.read(fsize - len(buf))
        if not chunk:
            break
        buf += chunk
        if len(buf) >= fsize:
            frame, buf = buf[:fsize], buf[fsize:]
            try:
                q.put(frame, timeout=1)
            except queue.Full:
                pass   # 发端跟不上丢旧帧
    p.kill()

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('host')
    ap.add_argument('--src', default=None)
    ap.add_argument('--fps', type=int, default=30)
    ap.add_argument('--rotate', choices=['none', 'cw', 'ccw'], default='none',
                    help='横构图源旋转: cw=顺时针90° ccw=逆时针 none=不转(竖构图源选这个)')
    args = ap.parse_args()
    global args_rotate
    args_rotate = args.rotate

    q = queue.Queue(maxsize=4)
    stop = threading.Event()
    threading.Thread(target=grab_frames, args=(args.src, args.fps, q, stop), daemon=True).start()

    while True:
        try:
            s = socket.create_connection((args.host, 8080), timeout=5)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            print(f'[push] connected {args.host}:8080')
            break
        except OSError as e:
            print(f'[push] connect fail {e}, retry in 2s')
            time.sleep(2)

    prev = None
    sent = 0
    bytes_acc = 0
    t0 = time.time()
    try:
        while True:
            frame = q.get()
            if prev is None:
                prev = bytearray(b'\xff' * (W * H))   # 首帧全变
            payload, changed = encode_frame(frame, prev)
            s.sendall(payload)
            sent += 1
            bytes_acc += len(payload)
            el = time.time() - t0
            if el >= 5:
                print(f'[push] {sent/el:.1f}fps avg {bytes_acc/el/1024:.0f}KB/s stripes={changed}')
                sent = 0; bytes_acc = 0; t0 = time.time()
    except (BrokenPipeError, ConnectionResetError, KeyboardInterrupt) as e:
        print(f'[push] end: {e}')
    finally:
        stop.set()
        try:
            s.close()
        except Exception:
            pass

if __name__ == '__main__':
    main()
