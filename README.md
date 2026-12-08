# Guitarra Acústica (GTK3 + C)

Pequeño simulador de guitarra acústica escrito en C con interfaz GTK3.

![img1](img1.png)

## Características
- 6 cuerdas (afinación estándar E2 A2 D3 G3 B3 E4)
- Acordes predefinidos (E, A, D, G, C, Am, Em, Dm, F, A7, E7, D7, B7, G7, C7)
- Reproducción de sonido por síntesis Karplus-Strong (sonido de cuerda pulsada)
- Salida de audio mediante PulseAudio (`libpulse-simple`)
- Interfaz gráfica GTK3:
  - Botones para tocar acordes con el mouse
  - Teclas del teclado asignadas a cada acorde
  - Control de volumen
  - Botón para silenciar
  - Botón de "rasgueo al aire"
- **Configuración de teclas y acordes editable**:
  - Cambiar nombre del acorde
  - Cambiar trastes por cuerda (usar `X` o `-1` para cuerda apagada)
  - Asignar una tecla diferente a cada acorde
  - Agregar o eliminar acordes
- La configuración se guarda automáticamente en `~/.config/guitarra_acustica/config.ini`
  
 ![img1](img2.png)

## Dependencias (Ubuntu/Debian)
```bash
sudo apt install build-essential libgtk-3-dev libpulse-dev
```

## Compilar
```bash
make
```

## Ejecutar
```bash
./guitarra
```

## Uso
- Haz clic en un acorde o presiona la tecla asignada.
- Abre **"Configurar acordes / teclas"** para personalizar:
  1. Edita los trastes (columnas E2, A2, D3, G3, B3, E4).
  2. Pulsa **"Tecla..."** y presiona la tecla que quieras asignar.
  3. Pulsa **"Guardar"**.

## Notas
- Si no hay servidor PulseAudio disponible, el programa mostrará un error en la consola pero la interfaz seguirá abriéndose.
- El sonido es sintetizado (no samples), pensado como demo ligera.
