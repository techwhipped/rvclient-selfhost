@echo off
rem Lets your backend's admin panel start / stop / restart the game servers on this machine.
rem First time: node box-agent.mjs --backend http://<backend address>:9977 --box <box id> --key <box key>
cd /d "%~dp0"
node box-agent.mjs
pause
