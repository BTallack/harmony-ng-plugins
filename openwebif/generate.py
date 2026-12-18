"""Generate manifest and the C allowlist together."""
import json
from pathlib import Path
keys = dict(DirectionUp=103, DirectionDown=108, DirectionLeft=105, DirectionRight=106,
            Select=352, Exit=174, Menu=139, Info=358, Guide=365, Favorites=364,
            ChannelUp=402, ChannelDown=403, VolumeUp=115, VolumeDown=114, Mute=113,
            Red=398, Green=399, Yellow=400, Blue=401, Play=207, Pause=119,
            PlayPause=164, Stop=128, Record=167, Rewind=168, FastForward=208,
            Previous=165, Next=163, TV=377, Radio=385, Audio=392, Subtitle=370,
            Teletext=388, Video=393, Help=138, Back=158)
keys.update({f'Number{i}': i+1 if i else 11 for i in range(10)})
paths = {k:f'/api/remotecontrol?command={v}' for k,v in keys.items()}
paths.update(PowerOn='/api/powerstate?newstate=4', PowerOff='/api/powerstate?newstate=5',
             PowerToggle='/api/powerstate?newstate=0')
fields = [dict(key='ip_address',label='Receiver IPv4',type='string',placeholder='192.0.2.10'),
          dict(key='port',label='HTTP port',type='number',default=80),
          dict(key='username',label='Username (optional)',type='string'),
          dict(key='password',label='Password (HTTP Basic, unencrypted)',type='password')]
manifest = dict(id='openwebif', name='OpenWebif for Enigma2', version='0.1.0',
                author='Maximilian Schaar',
                description='Local Enigma2 remote for trusted LANs. Optional HTTP Basic authentication.',
                entrypoint='bin/openwebif', files=['manifest.json','bin/openwebif'],
                device_definition=dict(device_type='enigma2',display_name='Enigma2 (OpenWebif)',
                config_fields=fields, default_commands=[dict(name=k,keyCode='PLUGIN:openwebif:'+k) for k in paths]))
Path('manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
with open('commands.inc','w') as f:
    for name,path in paths.items():
        repeat = name.startswith(('Direction','Channel','Volume'))
        print(f'    {{"{name}", "{path}", {int(repeat)}}},',file=f)
