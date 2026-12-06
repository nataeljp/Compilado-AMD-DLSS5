@echo off
setlocal
set "PY312=C:\Users\natael\AppData\Local\Programs\Python\Python312\python.exe"
if not exist "%PY312%" (
    echo Python 3.12 com numpy/cv2/scipy nao encontrado em: %PY312%
    pause
    exit /b 1
)
"%PY312%" "%~dp0comparador_2x.py" %*
