from lockzhiner_vision_module.periphery import USART1


def read_exactly(usart, total_bytes):
    """累积读取 exactly total_bytes 个字节"""
    buffer = bytearray()
    while len(buffer) < total_bytes:
        chunk = usart.read(total_bytes - len(buffer))
        if not chunk:
            continue
        buffer.extend(chunk.encode('latin1'))
    return bytes(buffer)


if __name__ == "__main__":
    usart = USART1()
    if not usart.open(115200):
        print("Failed to open usart.")
        exit(1)

    print("Start receiving serial port data (waiting for 1024 bytes per output)...")

    while True:
        data = read_exactly(usart, 12)
        print(f"Received {len(data)} bytes: {data}...")
