@ECHO OFF
python "%~dp0regen-protos.py"
EXIT /B %ERRORLEVEL%
