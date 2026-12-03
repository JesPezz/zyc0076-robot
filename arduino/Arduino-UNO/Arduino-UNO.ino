#include    <Servo.h>
#include    <Wire.h>

// INA219 (tension/corriente del pack): I2C por A4=SDA y A5=SCL, que estan
// libres porque los sensores de linea usan A0-A2. Alimentado a 5 V del shield.
#define INA_ADDR 0x40

// servo control pin
#define MOTOR_PIN           9
// PWM control pin
#define PWM1_PIN            5
#define PWM2_PIN            6
// 74HCT595N chip pin
#define SHCP_PIN            2                               // The displacement of the clock
#define EN_PIN              7                               // Can make control
#define DATA_PIN            8                               // Serial data
#define STCP_PIN            4                               // Memory register clock            
// 超声波控制引脚
#define Trig_PIN            12
#define Echo_PIN            13
// 循迹控制引脚
#define LEFT_LINE_TRACJING      A0
#define CENTER_LINE_TRACJING    A1
#define RIGHT_LINE_TRACJING     A2

Servo MOTORservo;

const int Forward       = 92;                               // forward
const int Backward      = 163;                              // back
const int Turn_Left     = 149;                              // left translation
const int Turn_Right    = 106;                              // Right translation 
const int Top_Left      = 20;                               // Upper left mobile
const int Bottom_Left   = 129;                              // Lower left mobile
const int Top_Right     = 72;                               // Upper right mobile
const int Bottom_Right  = 34;                               // The lower right move
const int Stop          = 0;                                // stop
const int Counterclockwise  = 172;                              // Counterclockwise rotation
const int Clockwise     = 83;                               // Rotate clockwise
const int Moedl1        = 25;                               // model1
const int Moedl2        = 26;                               // model2
const int Moedl3        = 27;                               // model3
const int Moedl4        = 28;                               // model4
const int MotorLeft     = 230;                              // servo turn left
const int MotorRight    = 231;                              // servo turn right
const int MotorCenter   = 232;                              // servo return to center
const int Ota           = 254;                              // OTA del UNO: salta al bootloader (lo usa el ESP32)

int Left_Tra_Value;
int Center_Tra_Value;
int Right_Tra_Value;
int Black_Line = 400;

int leftDistance = 0;
int middleDistance = 0;
int rightDistance = 0;

byte RX_package[3] = {0};
uint16_t angle = 90;
byte order = Stop;
char model_var = 0;
int UT_distance = 0;

uint16_t bat_mv = 0;      // tension del pack en mV (0 = no hay INA o no responde)
int16_t  bat_ma = 0;      // corriente en mA (negativa = cargando)
bool bat_baja = false;    // pack hundido: no se mueve hasta rearmar

void setup()
{
    Serial.setTimeout(10);
    Serial.begin(115200);

    MOTORservo.attach(MOTOR_PIN);

    pinMode(SHCP_PIN, OUTPUT);
    pinMode(EN_PIN, OUTPUT);
    pinMode(DATA_PIN, OUTPUT);
    pinMode(STCP_PIN, OUTPUT);
    pinMode(PWM1_PIN, OUTPUT);
    pinMode(PWM2_PIN, OUTPUT);

    pinMode(Trig_PIN, OUTPUT);
    pinMode(Echo_PIN, INPUT);

    pinMode(LEFT_LINE_TRACJING, INPUT);
    pinMode(CENTER_LINE_TRACJING, INPUT);
    pinMode(RIGHT_LINE_TRACJING, INPUT);

    MOTORservo.write(angle);

    inaInit();

    Motor(Stop, 0);
}

// Config + calibracion del INA219. Va en el positivo del pack (shunt de 0,1 ohm
// entre VIN+ y VIN-), asi que la corriente es la del robot entero.
void inaInit()
{
    Wire.begin();
    Wire.beginTransmission(INA_ADDR);   // 32 V, +-320 mV, 12 bits, continuo
    Wire.write(0x00); Wire.write(0x39); Wire.write(0x9F);
    Wire.endTransmission();
    Wire.beginTransmission(INA_ADDR);   // calibracion: LSB de corriente = 100 uA
    Wire.write(0x05); Wire.write(0x10); Wire.write(0x00);
    Wire.endTransmission();
}

static uint16_t inaReg(uint8_t reg)
{
    Wire.beginTransmission(INA_ADDR);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return 0xFFFF;
    if (Wire.requestFrom((uint8_t)INA_ADDR, (uint8_t)2) != 2) return 0xFFFF;
    uint16_t v = (uint16_t)Wire.read() << 8;
    v |= Wire.read();
    return v;
}

// Lee el pack cada 500 ms y corta los motores si se hunde. 6,2 V son 3,1 V por
// celda: por debajo la caida de tension se lleva el Arduino y las celdas sufren.
void bateria()
{
    static unsigned long last = 0;
    if (millis() - last < 500) return;
    last = millis();
    uint16_t bus = inaReg(0x02);
    if (bus == 0xFFFF) return;                    // sin INA: se ignora
    bat_mv = (bus >> 3) * 4;                      // LSB = 4 mV
    bat_ma = (int16_t)(inaReg(0x04)) / 10;        // LSB = 100 uA -> mA
    if (bat_mv < 6000) bat_mv = 0;                // lectura absurda: se descarta
    if (bat_mv && bat_mv < 6200) { bat_baja = true; Motor(Stop, 0); }
}

void loop()
{
    RXpack_func();
    bateria();
    switch (model_var)
    {
    case 0:
        model1_func(order);
        reportSensors();
        break;
    case 1:
        model2_func();      // OA model
        break;
    case 2:
        model3_func();      // follow model
        break;
    case 3:
        model4_func();      // Tracking model
        break;
    }
    
}

void model1_func(byte orders)
{
    switch (orders)
    {
    case Stop:
        Motor(Stop, 0);
        break;
    case Forward:
        Motor(Forward, 180);
        break;
    case Backward:
        Motor(Backward, 180);
        break;
    case Turn_Left:
        Motor(Turn_Left, 180);
        break;
    case Turn_Right:
        Motor(Turn_Right, 180);
        break;
    case Top_Left:
        Motor(Top_Left, 180);
        break;
    case Top_Right:
        Motor(Top_Right, 180);
        break;
    case Bottom_Left:
        Motor(Bottom_Left, 180);
        break;
    case Bottom_Right:
        Motor(Bottom_Right, 180);
        break;
    case Counterclockwise:
        Motor(Counterclockwise, 180);
        break;
    case Clockwise:
        Motor(Clockwise, 180);
        break;
    case MotorLeft:
        motorleft();
        break;
    case MotorRight:
        motorright();
        break;
    case MotorCenter:
        motorcenter();
        break;
    default:
        // Serial.println(".");
        order = 0;
        Motor(Stop, 0);
        break;
    }
}

void model2_func()      // OA
{
    MOTORservo.write(90);
    UT_distance = SR04(Trig_PIN, Echo_PIN);
    middleDistance = UT_distance;

    if (middleDistance <= 40) 
    {
        Motor(Stop, 0);
        for(int i = 0;i < 500;i++){
          delay(1);
          RXpack_func();
          if(model_var != 1)
            return ;
        }
        MOTORservo.write(10);
        for(int i = 0;i < 300;i++){
          delay(1);
          RXpack_func();
          if(model_var != 1)
            return ;
        }
        rightDistance = SR04(Trig_PIN, Echo_PIN);//SR04();
        MOTORservo.write(90);
        for(int i = 0;i < 300;i++){
          delay(1);
          RXpack_func();
          if(model_var != 1)
            return ;
        }
        MOTORservo.write(170);
        for(int i = 0;i < 300;i++){
          delay(1);
          RXpack_func();
          if(model_var != 1)
            return ;
        }
        leftDistance = SR04(Trig_PIN, Echo_PIN);//SR04();
        MOTORservo.write(90);
        if((rightDistance < 20) && (leftDistance < 20)){

            Motor(Backward, 180);
            for(int i = 0;i < 1000;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
            Motor(Counterclockwise, 250); 
            for(int i = 0;i < 500;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
        }
        else if(rightDistance < leftDistance) {
            // v1.31 ruedas omnidireccionales: con hueco a la izquierda se desliza
            // en diagonal hacia alli (Top_Left) sin girar sobre el eje; se avanza
            // de lado manteniendo el morro hacia el pasillo.
            Motor(Top_Left, 200);
            for(int i = 0;i < 600;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
        }
        else if(rightDistance > leftDistance){
            // mismo criterio por la derecha (Top_Right)
            Motor(Top_Right, 200);
            for(int i = 0;i < 600;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
        }
        else{
            Motor(Backward, 180);
            for(int i = 0;i < 500;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
            Motor(Clockwise, 250); 
            for(int i = 0;i < 500;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
        }
    }
    else 
    {
        // v1.33: si manda avanzar y el sonar no cambia (atasco con un objeto
        // mas bajo que el sensor) durante ~2 s, o si los sensores de linea ven
        // algo oscuro, retrocede y gira para desatascarse.
        static int lastDist = -1;
        static int stuck = 0;
        bool lineaNegra = (analogRead(LEFT_LINE_TRACJING) < Black_Line) ||
                          (analogRead(CENTER_LINE_TRACJING) < Black_Line) ||
                          (analogRead(RIGHT_LINE_TRACJING) < Black_Line);
        if (lastDist >= 0 && abs(UT_distance - lastDist) < 3) stuck++;
        else stuck = 0;
        lastDist = UT_distance;
        if (stuck > 20 || lineaNegra) {
            Motor(Backward, 180);
            for(int i = 0;i < 700;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
            Motor(Counterclockwise, 250);
            for(int i = 0;i < 600;i++){
              delay(1);
              RXpack_func();
              if(model_var != 1)
                return ;
            }
            stuck = 0;
            lastDist = -1;
        } else {
            Motor(Forward, 250);
        }
    }
}

void model3_func()      // follow model
{
    MOTORservo.write(90);  
    UT_distance = SR04(Trig_PIN, Echo_PIN);
    Serial.println(UT_distance);
    if (UT_distance < 15)
    {
        Motor(Backward, 200);
    }
    else if (15 <= UT_distance && UT_distance <= 20)
    {
        Motor(Stop, 0);
    }
    else if (20 <= UT_distance && UT_distance <= 25)
    {
        Motor(Forward, 180);
    }
    else if (25 <= UT_distance && UT_distance <= 50)
    {
        Motor(Forward, 220);
    }
    else
    {
        Motor(Stop, 0);
    }
}

void model4_func()      // tracking model
{
    MOTORservo.write(90);
    Left_Tra_Value = analogRead(LEFT_LINE_TRACJING);
    Center_Tra_Value = analogRead(CENTER_LINE_TRACJING);
    Right_Tra_Value = analogRead(RIGHT_LINE_TRACJING);
    if (Left_Tra_Value < Black_Line && Center_Tra_Value >= Black_Line && Right_Tra_Value < Black_Line)
    {
        Motor(Forward, 250);
    }
    else if (Left_Tra_Value >= Black_Line && Center_Tra_Value >= Black_Line && Right_Tra_Value < Black_Line)
    {
        Motor(Counterclockwise, 220);
    }
    else if (Left_Tra_Value >= Black_Line && Center_Tra_Value < Black_Line && Right_Tra_Value < Black_Line)
    {
        Motor(Counterclockwise, 250);
    }
    else if (Left_Tra_Value < Black_Line && Center_Tra_Value < Black_Line && Right_Tra_Value >= Black_Line)
    {
        Motor(Clockwise, 250);
    }
    else if (Left_Tra_Value < Black_Line && Center_Tra_Value >= Black_Line && Right_Tra_Value >= Black_Line)
    {
        Motor(Clockwise, 220);
    }
    else if (Left_Tra_Value >= Black_Line && Center_Tra_Value >= Black_Line && Right_Tra_Value >= Black_Line)
    {
        Motor(Stop, 0);
    }
}
void motorleft()  //servo
{
    MOTORservo.write(angle);
    angle+=1;
    if(angle >= 180) angle = 180;
    delay(20);
}
void motorright() //servo
{
    MOTORservo.write(angle);
    angle-=1;
    if(angle <= 1) angle = 1;
    delay(20);
}
void motorcenter() //servo
{
    angle=90;
    MOTORservo.write(angle);
}
void Motor(int Dir, int Speed)      // motor drive
{
    if (bat_baja && Dir != Stop) Dir = Stop;   // pack hundido: no se mueve
    digitalWrite(EN_PIN, LOW);
    analogWrite(PWM1_PIN, Speed);
    analogWrite(PWM2_PIN, Speed);

    digitalWrite(STCP_PIN, LOW);
    shiftOut(DATA_PIN, SHCP_PIN, MSBFIRST, Dir);
    digitalWrite(STCP_PIN, HIGH);
}

float SR04(int Trig, int Echo)      // ultrasonic measured distance
{
    digitalWrite(Trig, LOW);
    delayMicroseconds(2);
    digitalWrite(Trig, HIGH);
    delayMicroseconds(10);
    digitalWrite(Trig, LOW);
    // 25 ms de tope (~4 m): sin eco, el defecto de pulseIn es 1 s y bloquea el bucle.
    // Sin eco pulseIn devuelve 0, y 0 cm se leia como "pared pegada": los modos
    // automaticos frenaban y giraban sin motivo. 999 = no hay nada delante.
    unsigned long us = pulseIn(Echo, HIGH, 25000);
    float distance = (us == 0) ? 999.0 : us / 58.00;
    delay(10);
    
    return distance;
}

// Modo manual: el sonar y los sensores de linea antes solo se leian en los modos
// automaticos. Ahora informan al ESP32 (y al monitor serie) para verlos en la pagina.
void reportSensors()
{
    static unsigned long last = 0;
    if (millis() - last < 300) return;
    last = millis();
    Serial.print(F("D:"));
    Serial.print((int)SR04(Trig_PIN, Echo_PIN));
    Serial.println(F(" V7"));  // marca de version: se ve en el conteo de bytes de /unoprobe
    Serial.print(F("L:"));
    Serial.print(analogRead(LEFT_LINE_TRACJING));
    Serial.print(F(","));
    Serial.print(analogRead(CENTER_LINE_TRACJING));
    Serial.print(F(","));
    Serial.println(analogRead(RIGHT_LINE_TRACJING));
    Serial.print(F("B:"));
    Serial.print(bat_mv);
    Serial.print(F(","));
    Serial.println(bat_ma);
}

void RXpack_func()  //Receive data
{
    if(Serial.available() > 0)
    {
        delay(1);                                           // delay 1MS
        if(Serial.readBytes(RX_package, 3))
        {
            if (RX_package[0] == 0xA5 && RX_package[2] == 0x5A)     // The header and tail of the packet are verified
            {
                order = RX_package[1];
                Serial.println(order);
                if (order == Ota)                               // OTA del UNO: saltar al bootloader
                {
                    Serial.flush();                             // que el "254" salga antes del salto
                    cli();
                    // optiboot solo espera el sync si MCUSR esta a 0 ("application
                    // request"); con un reset por watchdog se va directo a la app.
                    MCUSR = 0;
                    ((void (*)(void))0)();                      // vector de reset sin resetear
                }
                if(order == Moedl1) 
                {
                    model_var = 0;
                }
                else if (order == Moedl2)
                {
                    model_var = 1;
                }
                else if (order == Moedl3)
                {
                    model_var = 2;
                }
                else if (order == Moedl4)
                {
                    model_var = 3;
                }
            }
        }
    }
}
