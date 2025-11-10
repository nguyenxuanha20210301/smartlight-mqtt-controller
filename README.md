### Mo ESP-IDF Terminal:
```
cd C:\Users\Admin\Desktop\smartlight-mqtt\controller
idf.py menuconfig
```
Vao SmartLight Controller Config chinh cac thong so cho phu hop 

### Build & flash:
ket noi ESP32:
```
idf.py build
idf.py -p COMX flash
idf.py -p COMX monitor
```
ket qua hien thi dung:
```
I (3307) wifi:connected with Phòng 503, ...
I CTRL: Got IP: 192.168.0.69
I MQTT: connected
I CTRL: SUB iot/dev01/cmd
I CTRL: PUB state ...
```