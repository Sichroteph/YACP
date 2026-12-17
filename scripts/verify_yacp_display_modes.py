"""Check mode switching, locked controls and preserved Classic preferences on synthetic SDs."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import time
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen

from verify_yacp_simulator_stats import create_fixture
from verify_yacp_home_layout import simulate


def fixture(output, action=None):
    output.mkdir(parents=True, exist_ok=False)
    sd = create_fixture(output)
    path = sd/'.crosspoint/settings.json'
    values = json.loads(path.read_text())
    values.update(refreshFrequency=6, textAntiAliasing=1, trackReadingStats=0)
    if action is not None:
        values['refreshAction'] = action
    path.write_text(json.dumps(values))
    return sd


def require_settings_screen(log, title):
    assert f'Settings screen: {title}' in log, f'Expected settings screen: {title}'
    assert 'Entering activity: Keyboard' not in log and 'Entering activity: Wifi' not in log, 'Wrong settings route'


def ui(program, output):
    sd = fixture(output, 0)
    # Home > Settings > Display > Screen refresh. Do not wrap Up into Network.
    start = ['1800:BACK:100'] + [f'{2600+i*500}:DOWN:100' for i in range(4)]
    start += ['5100:CONFIRM:100', '6000:DOWN:100', '6500:CONFIRM:100',
              '7200:DOWN:100', '7600:DOWN:100', '8100:CONFIRM:100']
    actions = start + ['9000:DOWN:100', '9500:CONFIRM:100', '10500:UP:100', '11500:CONFIRM:100',
                       '13000:UP:100', '13500:CONFIRM:100', '14500:BACK:100',
                       '15000:DOWN:100', '15400:DOWN:100', '15800:DOWN:100', '16200:CONFIRM:100',
                       '17200:BACK:100', '18000:UP:100', '18400:UP:100', '18800:CONFIRM:100',
                       '19200:DOWN:100', '19600:CONFIRM:100', '21000:CONFIRM:100', '21400:UP:100',
                       '21800:BACK:100', '23000:BACK:100', '23500:BACK:100', '25000:QUIT']
    log = simulate(program, output/'capture', sd, actions,
                   [(8700,'screen-refresh'), (10000,'classic-help'), (11000,'magic-help'),
                    (12200,'magic-locked'), (14000,'cleanup-locked'), (16800,'smoothing-locked'),
                    (20400,'classic-restored'), (22400,'cancelled')])
    require_settings_screen(log, 'Display')
    require_settings_screen(log, 'Screen refresh')
    assert 'Settings selection: Screen refresh / Display mode' in log
    assert 'Settings selection: Screen refresh / Cleanup interval' in log
    assert 'Settings selection: Screen refresh / Text Anti-Aliasing' in log
    saved = json.loads((sd/'.crosspoint/settings.json').read_text())
    assert (saved['refreshAction'], saved['refreshFrequency'], saved['textAntiAliasing']) == (0,6,1), saved

    text = output/'text-style'
    sd = fixture(text, 2)
    actions = ['1800:BACK:100'] + [f'{2600+i*500}:DOWN:100' for i in range(4)]
    actions += ['5100:CONFIRM:100', '6000:DOWN:100', '6400:DOWN:100', '6900:CONFIRM:100',
                '7600:CONFIRM:100', '8500:DOWN:100', '9000:DOWN:100', '9500:DOWN:100',
                '10500:RIGHT:100', '11000:RIGHT:100', '11500:RIGHT:100', '12000:RIGHT:100',
                '13000:CONFIRM:100', '14500:BACK:100', '16000:BACK:100', '18000:QUIT']
    log = simulate(program, text/'capture', sd, actions,
                   [(12300,'aa-disabled'), (13800,'aa-still-disabled')])
    require_settings_screen(log, 'Reader')
    assert 'Entering activity: TextSettings' in log
    saved = json.loads((sd/'.crosspoint/settings.json').read_text())
    assert saved['textAntiAliasing'] == 1, 'Locked AA changed the saved Classic preference'
    assert saved['refreshAction'] == 2
    assert (saved['focusReadingEnabled'], saved['hyphenationEnabled'], saved['embeddedStyle']) == (0,0,1), 'Wrong text-style row toggled'


def api(program, output, board):
    sd = fixture(output, None if board == 'x3' else 2)
    (sd/'.crosspoint/wifi.json').write_text(json.dumps({'lastConnectedSsid':'LocalQA','credentials':[
        {'ssid':'LocalQA','password_obf':'','password_len':0,'password_crc32':0}]}))
    with socket.socket() as reservation:
        reservation.bind(('127.0.0.1',0))
        port = reservation.getsockname()[1]
    base = f'http://127.0.0.1:{port}'
    def get():
        with urlopen(base+'/api/settings',timeout=2) as response:
            return {s['key']:s for s in json.load(response)}
    def post(payload, expected=200):
        request = Request(base+'/api/settings',data=json.dumps(payload).encode(),method='POST',
                          headers={'Content-Type':'application/json'})
        try: response = urlopen(request,timeout=3)
        except HTTPError as error: response = error
        with response: assert response.status == expected,(payload,response.status,response.read())
    phases = ('initial','reload') if board == 'x3' else ('initial',)
    for phase in phases:
        enter = '1800:BACK:100' if board == 'x3' else '1800:TAP:240,756'
        actions = [enter,'2600:DOWN:100','3000:DOWN:100','3400:DOWN:100',
                   '4200:CONFIRM:100','6000:CONFIRM:100','22000:QUIT']
        env = dict(os.environ,SDL_VIDEODRIVER='offscreen',CROSSPOINT_SIM_SD=str(sd),
                   CROSSPOINT_SIM_HTTP_PORT=str(port),CROSSPOINT_SIM_WIFI_NETWORKS='LocalQA:-40:open',
                   CROSSPOINT_SIM_INPUT_SCRIPT=';'.join(actions))
        with (output/f'{phase}.log').open('x') as log:
            process = subprocess.Popen([str(program)],cwd=output,env=env,stdout=log,stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic()+18
                while True:
                    try:
                        state = get()
                        break
                    except (URLError,TimeoutError):
                        if process.poll() is not None or time.monotonic()>deadline:
                            raise RuntimeError('Settings API did not start')
                        time.sleep(.2)
                assert 'refreshAction' not in state
                if board == 'pro':
                    assert state['displayMode']['value'] == 1
                    assert not state['displayMode']['magicFlashAvailable']
                    assert state['displayMode']['disabledOptions'] == [0]
                    assert state['displayMode']['availabilityHint'] == 'Not yet available for this device.'
                    post({'displayMode':0},400)
                    post({'displayMode':1})
                    state=get()
                    assert (state['refreshFrequency']['value'],state['textAntiAliasing']['value']) == (6,1)
                else:
                    assert state['displayMode']['value']==0
                    assert state['refreshFrequency']['value']==0
                    assert state['textAntiAliasing']['value']==0
                    assert state['refreshFrequency']['disabled'] and state['textAntiAliasing']['disabled']
                    expected=(6,1) if phase=='initial' else (4,0)
                    assert (state['refreshFrequency']['classicValue'],state['textAntiAliasing']['classicValue'])==expected
                    post({'refreshFrequency':2,'textAntiAliasing':1})
                    post({'displayMode':1})
                    state=get()
                    assert (state['refreshFrequency']['value'],state['textAntiAliasing']['value'])==expected
                    assert not state['refreshFrequency']['disabled'] and not state['textAntiAliasing']['disabled']
                    post({'refreshFrequency':4,'textAntiAliasing':0})
                    post({'displayMode':0,'refreshFrequency':3,'textAntiAliasing':1})
                    state=get()
                    assert (state['refreshFrequency']['classicValue'],state['textAntiAliasing']['classicValue'])==(4,0)
                    post({'displayMode':2,'textAntiAliasing':1},400)
                    assert get()['displayMode']['value']==0
                assert process.wait(timeout=25)==0
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
    return {'passed':True,'board':board,'phases':len(phases),'hardware_validated':False}


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('program',type=Path)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--board',choices=('x3','pro'),required=True)
    p.add_argument('--ui',action='store_true')
    a=p.parse_args()
    program=a.program.resolve(strict=True)
    output=a.output.absolute()
    if a.ui:
        assert a.board=='x3'
        ui(program,output)
        result={'passed':True,'ui':True,'hardware_validated':False}
    else: result=api(program,output,a.board)
    (output/'result.json').write_text(json.dumps(result,indent=2))
    print(json.dumps(result))
