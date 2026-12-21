#!/usr/bin/env python3
"""验证控制进程到两台 SFU 的会议管理、代次隔离与回收链路，仅用标准库。"""
import argparse
import base64
import json
import os
from pathlib import Path
import secrets
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from urllib.parse import urlsplit


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def port(kind=socket.SOCK_STREAM):
    with socket.socket(type=kind) as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def post(base, path, body, token='', expected=200):
    request = urllib.request.Request(base + path, json.dumps(body).encode(),
        {'Content-Type': 'application/json', 'Authorization': 'Bearer ' + token})
    try:
        response = urllib.request.urlopen(request, timeout=5)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        if expected is not None:
            check(response.status == expected, f'{path}: HTTP {response.status}, expected {expected}: {value}')
        return value


def get(base, path, expected=200):
    try:
        response = urllib.request.urlopen(base + path, timeout=2)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        value = json.load(response)
        if expected is not None:
            check(response.status == expected, f'{path}: HTTP {response.status}, expected {expected}')
        return value


def eventually(call, timeout=8):
    deadline = time.monotonic() + timeout
    while True:
        value = call()
        if value:
            return value
        check(time.monotonic() < deadline, 'condition did not converge')
        time.sleep(.05)


class WebSocket:
    def __init__(self, url):
        parsed = urlsplit(url)
        self.sock = socket.create_connection((parsed.hostname, parsed.port), timeout=4)
        key = base64.b64encode(secrets.token_bytes(16)).decode()
        self.sock.sendall((f'GET {parsed.path} HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n'
            'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: packetia\r\n'
            f'Sec-WebSocket-Key: {key}\r\n\r\n').encode())
        response = b''
        while not response.endswith(b'\r\n\r\n'):
            response += self.read(1)
            check(len(response) < 16384, 'oversize upgrade response')
        check(b' 101 ' in response, 'upgrade failed')
        self.notifications = []

    def close(self):
        self.sock.close()

    def read(self, size):
        result = b''
        while len(result) < size:
            chunk = self.sock.recv(size - len(result))
            check(chunk, 'WebSocket closed unexpectedly')
            result += chunk
        return result

    def send(self, body, opcode=1):
        body = json.dumps(body).encode() if opcode == 1 else body
        size = len(body)
        header = bytes([128 | opcode])
        if size < 126:
            header += bytes([128 | size])
        elif size < 65536:
            header += bytes([254]) + struct.pack('!H', size)
        else:
            header += bytes([255]) + struct.pack('!Q', size)
        mask = secrets.token_bytes(4)
        self.sock.sendall(header + mask + bytes(v ^ mask[i % 4] for i, v in enumerate(body)))

    def receive(self):
        message = b''
        while True:
            first, second = self.read(2)
            size = second & 127
            if size == 126:
                size = struct.unpack('!H', self.read(2))[0]
            elif size == 127:
                size = struct.unpack('!Q', self.read(8))[0]
            check(size <= 1024 * 1024 and not second & 128, 'invalid server frame')
            body = self.read(size)
            if first & 15 == 9:
                self.send(body, 10)
                continue
            check(first & 15 in (0, 1), 'unexpected server frame')
            message += body
            if first & 128:
                return json.loads(message)

    def reply(self):
        while True:
            value = self.receive()
            if value.get('type') in ('participants_changed', 'tracks_changed', 'permissions_changed'):
                self.notifications.append(value)
            else:
                return value

    def request(self, body):
        self.send(body)
        return self.reply()


class Process:
    def __init__(self, binary, name, config, directory, env, *, worker_address=None):
        path = directory / (name + '.json')
        path.write_text(json.dumps(config))
        self.log_path = directory / (name + '.log')
        self.node_id = config.get('node_id', '')
        self.service = 'agent-worker' if worker_address else ('sfu' if self.node_id else 'control')
        self.log = self.log_path.open('wb')
        self.process = subprocess.Popen([str(Path(binary).resolve()), worker_address or str(path)], env=env,
            stdout=self.log, stderr=subprocess.STDOUT, cwd=directory)
        try:
            self.wait_ready()
        except BaseException:
            if self.process.poll() is None:
                self.process.terminate()
                try:
                    self.process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait()
            self.log.close()
            raise

    def wait_ready(self):
        deadline = time.monotonic() + 16
        while b'PACKETIA_READY' not in self.log_path.read_bytes():
            check(self.process.poll() is None and time.monotonic() < deadline,
                'process startup failed: ' + self.log_path.read_text(errors='replace')[-5000:])
            time.sleep(.05)
        records = []
        for line in self.log_path.read_text(errors='replace').splitlines():
            try:
                record = json.loads(line)
            except ValueError:
                continue  # Third-party libraries may write their own stderr diagnostics.
            if isinstance(record, dict) and record.get('event') == 'process_ready':
                records.append(record)
        check(len(records) == 1, 'missing structured readiness event')
        ready = records[0]
        check(ready['service'] == self.service and ready['node_id'] == self.node_id,
            'incorrect process log identity')

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
                raise AssertionError('process shutdown timed out')
        self.log.close()
        check(self.process.returncode == 0, f'process exited with {self.process.returncode}')


class BrowserMedia:
    """Drive real browser media while this process controls the cluster outage."""
    def __init__(self, node, directory, env):
        root = Path(__file__).resolve().parents[1]
        self.log = (directory / 'browser.log').open('wb')
        try:
            browser_env = {key: value for key, value in env.items()
                if key not in ('PACKETIA_JWT_SECRET', 'PACKETIA_NODE_SECRETS', 'PACKETIA_NODE_SECRET',
                    'PACKETIA_AGENT_RPC_TOKEN')}
            self.process = subprocess.Popen([node, str(root / 'examples/webrtc-room/check-cluster-outage.mjs')],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.log, env=browser_env)
        except BaseException:
            self.log.close()
            raise

    def request(self, kind, **body):
        self.process.stdin.write((json.dumps(dict(body, type=kind)) + '\n').encode())
        self.process.stdin.flush()
        readable, _, _ = select.select([self.process.stdout], [], [], 60)
        check(readable, 'browser command timed out')
        line = self.process.stdout.readline()
        check(line, 'browser worker exited unexpectedly')
        reply = json.loads(line)
        check('error' not in reply, 'browser: ' + reply.get('error', ''))
        return reply['result']

    def stop(self):
        try:
            if self.process.poll() is None:
                try:
                    self.process.stdin.write(b'{"type":"stop"}\n')
                    self.process.stdin.flush()
                except BrokenPipeError:
                    pass
                try:
                    self.process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait()
                    raise AssertionError('browser shutdown timed out')
            check(self.process.returncode == 0, 'browser worker failed')
        finally:
            self.process.stdin.close()
            self.process.stdout.close()
            self.log.close()


def run(control, sfu, media_node=None, media_report=None, agent_worker=None, agent_worker_registry=False,
        agent_voice=False):
    processes, clients = [], []
    browser = None
    report = {'passed': False, 'source': 'browser-getStats', 'phases': []}
    with tempfile.TemporaryDirectory(prefix='packetia-meeting-') as temporary:
        directory = Path(temporary)
        secret = secrets.token_hex(32)
        credentials = {name: secrets.token_hex(32) for name in ('sfu-a', 'sfu-b')}
        env = dict(os.environ, PACKETIA_JWT_ISSUER='test', PACKETIA_JWT_SECRET=secret,
            PACKETIA_NODE_SECRETS=json.dumps(credentials), PACKETIA_LOG_MODE='console',
            PACKETIA_LOG_FORMAT='json', PACKETIA_LOG_LEVEL='info')
        public, internal = f'http://127.0.0.1:{port()}', f'http://127.0.0.1:{port()}'
        config = {'listen_ip': '127.0.0.1', 'http_port': urlsplit(public).port,
            'internal_listen_ip': '127.0.0.1', 'internal_http_port': urlsplit(internal).port,
            'account_database': str(directory / 'accounts.db'), 'cluster_database': str(directory / 'rooms.db'),
            'registration_enabled': True}
        try:
            if agent_worker_registry:
                config['voice_agent_worker_registry_enabled'] = True
                env['PACKETIA_AGENT_RPC_TOKEN'] = secrets.token_hex(32)
            elif agent_worker:
                worker_address = f'127.0.0.1:{port()}'
                config['voice_agent_worker_address'] = worker_address
                env['PACKETIA_AGENT_RPC_TOKEN'] = secrets.token_hex(32)
                # No audio is published during this job. Exercise voice session setup without a model.
                env['PACKETIA_AGENT_ASR_ADDRESS'] = f'127.0.0.1:{port()}' if agent_voice else ''
                env['PACKETIA_CUSTOMER_SUPPORT_ADDRESS'] = f'127.0.0.1:{port()}' if agent_voice else ''
                worker = Process(agent_worker, 'agent-worker', {}, directory, env, worker_address=worker_address)
                processes.append(worker)
            processes.insert(0, Process(control, 'control', config, directory, env))
            check(get(public, '/readyz')['status'] == 'ok', 'control readyz failed')
            with urllib.request.urlopen(public + '/healthz', timeout=2) as response:
                health = json.load(response)
                check(health['status'] == 'ok' and health['meeting_state'] == 3 and health['meeting_error'] == 0,
                    'control readiness did not report Running meeting module')
            nodes = {}
            for name in credentials:
                ws, udp, management = port(), port(socket.SOCK_DGRAM), port()
                node = {'node_id': name, 'listen_ip': '127.0.0.1', 'public_ip': '127.0.0.1',
                    'websocket_port': ws, 'udp_port': udp, 'control_url': internal,
                    'signaling_url': f'ws://127.0.0.1:{ws}/webrtc', 'max_rooms': 4 if agent_worker_registry else 1, 'max_participants': 16,
                    'management_url': f'http://127.0.0.1:{management}', 'internal_listen_ip': '127.0.0.1',
                    'internal_http_port': management, 'recording_directory': str(directory / name / 'recordings')}
                child = Process(sfu, name, node, directory, dict(env, PACKETIA_NODE_SECRET=credentials[name]))
                processes.append(child)
                nodes[name] = (node, child)
                check(get(node['management_url'], '/healthz')['node_id'] == name, 'SFU liveness failed')
                check(get(node['management_url'], '/readyz')['status'] == 'ok', 'registered SFU not ready')

            def account(name):
                post(public, '/api/v1/accounts', {'login': name, 'password': 'correct-password-123', 'display_name': name}, expected=201)
                return post(public, '/api/v1/sessions', {'login': name, 'password': 'correct-password-123'})

            owner, bob = account('owner'), account('bob')
            owner_token, bob_token = owner['session_token'], bob['session_token']
            rooms = [post(public, '/api/v1/rooms', {}, owner_token, 201)['room_id'] for _ in range(3)]

            if agent_worker_registry:
                verify_agent_dispatch(public, internal, directory, env, processes, agent_worker, owner_token, rooms)
                return

            def admit(room, token=owner_token):
                return post(public, '/api/v1/room-admissions', {'room_id': room}, token)

            def manage(room, action, body=None, expected=200, token=owner_token):
                return post(public, '/api/v1/rooms/' + action, dict(body or {}, room_id=room), token, expected)

            def connect(admission, kind='join', **extra):
                ws = WebSocket(admission['signaling_url'])
                clients.append(ws)
                result = ws.request(dict(type=kind, room_id=admission['room_id'], token=admission['token'], **extra))
                return ws, result

            a, b = admit(rooms[0]), admit(rooms[1])
            check(a['node_id'] != b['node_id'], 'rooms did not spread across nodes')
            post(public, '/api/v1/room-admissions', {'room_id': rooms[2]}, owner_token, 503)
            agent_path = '/api/v1/agent-sessions'
            post(public, agent_path, {'room_id': rooms[2]}, owner_token, 503)
            post(public, '/api/v1/room-members', {'room_id': rooms[0], 'user_id': bob['identity']['user_id'], 'role': 'speaker'}, owner_token)
            bob_admission = admit(rooms[0], bob_token)
            member, joined = connect(bob_admission)
            check(joined['type'] == 'joined', 'member join failed')
            post(public, agent_path, {'room_id': rooms[0]}, bob_token, 403)
            recording_target = {'publisher_id': joined['participant_id']}
            manage(rooms[0], 'recordings/start', recording_target, 401, token='')
            manage(rooms[0], 'recordings/start', recording_target, 403, token=bob_token)
            inactive = manage(rooms[0], 'recordings/start', recording_target, 409)
            check(inactive.get('code') == 'publication_not_active', 'recording accepted an inactive publication')
            missing = manage(rooms[0], 'recordings/start', {'publisher_id': 'missing'}, 404)
            check(missing.get('code') == 'participant_not_found', 'recording did not reject an unknown publisher')

            def start_agent(room):
                created = post(public, agent_path, {'room_id': room}, owner_token, 201)
                check(created['state'] == 'starting', 'agent creation did not dispatch the join')
                session = {'session_id': created['session_id']}

                def running_agent():
                    current = post(public, agent_path + '/get', session, owner_token)
                    check(current['state'] != 'failed', f'agent join failed: {current}')
                    return current if current['state'] == 'running' else None

                return eventually(running_agent)

            def wait_for_agent_removal(agent_session):
                eventually(lambda: post(public, agent_path + '/get', agent_session, owner_token, expected=None)
                    .get('error', {}).get('code') == 'agent_not_found')

            agent = start_agent(rooms[0])
            agent_session = {'session_id': agent['session_id']}
            agent_member = manage(rooms[0], 'participant', {'participant_id': agent['participant_id']})['participant']
            check(agent_member['subject_id'] == agent['agent_id'] and
                not agent_member['permissions']['can_publish'] and
                agent_member['permissions']['can_subscribe'] is agent_voice,
                'SFU participant did not have the expected Agent identity and media grant')
            first_page = manage(rooms[0], 'participants', {'limit': 1})
            continuation = {'limit': 1, 'revision': first_page['revision'], 'cursor': first_page['next_cursor']}
            second_page = manage(rooms[0], 'participants', continuation)
            check(first_page['assignment_id'] == second_page['assignment_id'] == a['assignment_id'] and
                first_page['participants'][0]['participant_id'] != second_page['participants'][0]['participant_id'],
                'room owner pagination did not keep the same assignment and revision')
            check(post(public, agent_path + '/stop', agent_session, owner_token)['state'] == 'stopping',
                'agent stop did not send leave')
            eventually(lambda: manage(rooms[0], 'participants')['total'] == 1)
            check(manage(rooms[0], 'participants', continuation, 409).get('code') == 'snapshot_changed',
                'room owner pagination did not detect a changed roster')
            wait_for_agent_removal(agent_session)
            closing_agent = start_agent(rooms[1])
            other, other_joined = connect(b)
            check(other_joined['type'] == 'joined', 'second node join failed')
            roster = manage(rooms[0], 'participants')
            check(roster['total'] == 1 and roster['participants'][0]['subject_id'] == bob['identity']['user_id'], 'owner backend list failed')
            participant = joined['participant_id']
            manage(rooms[0], 'participants', expected=403, token=bob_token)
            manage(rooms[0], 'participants/update', {'participant_id': participant, 'name': 'Changed',
                'metadata': 'meeting data', 'attributes': {'team': 'audio'}, 'permissions': {'can_subscribe': False}})
            check(manage(rooms[0], 'participant', {'participant_id': participant})['participant']['name'] == 'Changed', 'backend profile update missing')
            manage(rooms[0], 'participant', {'participant_id': 'missing'}, 404)
            role = post(public, '/api/v1/room-members', {'room_id': rooms[0], 'user_id': bob['identity']['user_id'], 'role': 'listener'}, owner_token)
            check(role['effective'] == 'next_join', 'persistent role update semantics missing')
            member.close()
            eventually(lambda: manage(rooms[0], 'participant', {'participant_id': participant})['participant']['state'] == 'reconnecting')
            refreshed = admit(rooms[0], bob_token)
            recovered, resumed = connect(refreshed, 'resume', participant_id=participant, resume_token=joined['resume_token'])
            check(resumed['type'] == 'resumed' and resumed['participant']['permissions']['can_publish'] and
                not resumed['participant']['permissions']['can_subscribe'], 'resume overwrote runtime permissions with new role')

            # 内部命令同时检查节点密钥、进程代次与房间代次。
            node_config = nodes[a['node_id']][0]
            command = dict(node_id=a['node_id'], instance_id=a['instance_id'], room_id=rooms[0],
                assignment_id=a['assignment_id'], command={'type': 'participants'})
            post(node_config['management_url'], '/internal/v1/rooms/command', command, 'incorrect', 401)
            post(node_config['management_url'], '/internal/v1/rooms/command', dict(command, instance_id='old-boot'), credentials[a['node_id']], 409)
            post(node_config['management_url'], '/internal/v1/rooms/command', dict(command, assignment_id='old-assignment'), credentials[a['node_id']], 409)

            manage(rooms[0], 'participants/remove', {'participant_id': participant})
            check(recovered.reply()['type'] == 'removed', 'kick notification missing')
            _, denied = connect(refreshed, 'resume', participant_id=participant, resume_token=joined['resume_token'])
            check(denied['type'] == 'error', 'kick left recovery credentials valid')
            # 旧代次等待节点确认回收后才能获得新代次。
            next_route = eventually(lambda: (lambda value: value if value['assignment_id'] != a['assignment_id'] else None)(admit(rooms[0], bob_token)))
            fresh, new_join = connect(next_route)
            check(new_join['type'] == 'joined' and not new_join['participant']['permissions']['can_publish'], 'new join ignored persistent role')
            new_owner, new_owner_joined = connect(admit(rooms[0]))
            check(new_owner_joined['type'] == 'joined', 'owner could not join the new assignment')
            new_page = manage(rooms[0], 'participants', {'limit': 1})
            check(new_page['revision'] == first_page['revision'] and new_page['assignment_id'] != first_page['assignment_id'],
                'test did not recreate a roster at the same revision under a new assignment')
            stale_page = manage(rooms[0], 'participants', continuation, 409)
            check(stale_page.get('error', {}).get('code') == 'snapshot_changed',
                'old cursor crossed room assignments at the same revision')
            new_owner.request({'type': 'leave'})
            released = post(internal, '/internal/v1/rooms/release', dict(node_id=a['node_id'], instance_id=a['instance_id'],
                room_id=rooms[0], assignment_id=a['assignment_id']), credentials[a['node_id']])
            check(not released['released'] and admit(rooms[0], bob_token)['assignment_id'] == next_route['assignment_id'], 'old release cleared new binding')
            _, old_join = connect(bob_admission)
            check(old_join.get('code') == 'stale_assignment', 'old JWT joined new epoch')
            fresh.request({'type': 'leave'})

            manage(rooms[1], 'end')
            check(other.reply()['type'] == 'removed', 'end did not notify second node')
            wait_for_agent_removal({'session_id': closing_agent['session_id']})
            manage(rooms[1], 'end')
            post(public, '/api/v1/room-admissions', {'room_id': rooms[1]}, owner_token, 410)
            c = admit(rooms[2])
            check(c['node_id'] == b['node_id'], 'end did not free node capacity')
            # Keep a real participant alive throughout the control-plane outage.
            observer, observer_joined = connect(c)
            check(observer_joined['type'] == 'joined', 'outage observer join failed')
            if agent_worker:
                interrupted_agent = start_agent(rooms[2])
                interrupted_session = {'session_id': interrupted_agent['session_id']}
                worker.stop()

                def worker_failure():
                    current = post(public, agent_path + '/get', interrupted_session, owner_token)
                    return current.get('error') if current['state'] == 'failed' else None

                check(eventually(worker_failure) == 'agent_worker_unavailable', 'worker exit did not fail the session')
                post(public, agent_path + '/stop', interrupted_session, owner_token)
                wait_for_agent_removal(interrupted_session)
                eventually(lambda: all(member['participant_id'] != interrupted_agent['participant_id']
                    for member in manage(rooms[2], 'participants')['participants']))
                print('PASS gRPC worker join, leave, SFU removal and worker shutdown')
            post(public, '/api/v1/room-members', {'room_id': rooms[2],
                'user_id': bob['identity']['user_id'], 'role': 'listener'}, owner_token)
            if media_node:
                media_owner, media_viewer = account('media-owner'), account('media-viewer')
                post(public, '/api/v1/room-members', {'room_id': rooms[2],
                    'user_id': media_owner['identity']['user_id'], 'role': 'speaker'}, owner_token)
                post(public, '/api/v1/room-members', {'room_id': rooms[2],
                    'user_id': media_viewer['identity']['user_id'], 'role': 'listener'}, owner_token)
                browser = BrowserMedia(media_node, directory, env)
                baseline = browser.request('start', publisher=admit(rooms[2], media_owner['session_token']),
                    viewer=admit(rooms[2], media_viewer['session_token']))
                report['phases'].append({'name': 'before-outage', 'states': baseline})
                isolation, isolation_joined = connect(admit(rooms[0]))
                check(isolation_joined['type'] == 'joined', 'recording isolation room did not join')
                verify_room_recording(manage, observer, rooms[2], rooms[0], baseline[0]['participant'],
                    nodes, c['node_id'])
                isolation.request({'type': 'leave'})
            # Refresh test credentials after browser startup so lease denial cannot
            # be confused with JWT expiry on a slow machine.
            c = admit(rooms[2])
            waiting_admission = admit(rooms[2], bob_token)
            # 控制面重启保留会议、用户会话与代次；SFU 不需要重建参与者。
            processes[0].stop()
            for node, _ in nodes.values():
                eventually(lambda node=node: get(node['management_url'], '/readyz', expected=None)['status'] == 'lease_expired', timeout=15)
                get(node['management_url'], '/readyz', expected=503)
                check(get(node['management_url'], '/healthz')['status'] == 'ok', 'lease expiry killed SFU liveness')
            # A valid pre-issued token must not bypass an expired node lease.
            _, unavailable_join = connect(waiting_admission)
            check(unavailable_join.get('code') == 'forbidden', 'expired lease admitted a new participant')
            _, unavailable_resume = connect(c, 'resume', participant_id=observer_joined['participant_id'],
                resume_token=observer_joined['resume_token'])
            check(unavailable_resume.get('code') == 'forbidden', 'expired lease admitted a resume')
            outage_node = nodes[c['node_id']][0]
            outage_command = dict(node_id=c['node_id'], instance_id=c['instance_id'], room_id=rooms[2],
                assignment_id=c['assignment_id'], command={'type': 'participants'})
            post(outage_node['management_url'], '/internal/v1/rooms/command', outage_command,
                credentials[c['node_id']], 503)
            roster = observer.request({'type': 'participants'})
            check(any(item['participant_id'] == observer_joined['participant_id'] for item in roster['participants']),
                'lease expiry destroyed the existing participant')
            if browser:
                progress = browser.request('progress')
                check([state['participant'] for state in progress['after']] ==
                    [state['participant'] for state in baseline], 'outage replaced browser participants')
                report['phases'].append({'name': 'control-stopped-lease-expired', **progress})
            processes[0] = Process(control, 'control-restarted', config, directory, env)
            for node, _ in nodes.values():
                eventually(lambda node=node: get(node['management_url'], '/readyz', expected=None)['status'] == 'ok')
            check(admit(rooms[2])['assignment_id'] == c['assignment_id'], 'control restart lost assignment')
            newcomer, newcomer_joined = connect(waiting_admission)
            check(newcomer_joined['type'] == 'joined', 'lease recovery did not reopen admission')
            # A fresh socket resumes an existing participant only after renewal.
            observer.close()
            def resume_observer():
                _, reply = connect(c, 'resume', participant_id=observer_joined['participant_id'],
                    resume_token=observer_joined['resume_token'])
                return reply if reply['type'] == 'resumed' else None
            check(eventually(resume_observer)['participant_id'] == observer_joined['participant_id'],
                'control recovery replaced the existing participant')
            if browser:
                progress = browser.request('progress')
                check([state['participant'] for state in progress['after']] ==
                    [state['participant'] for state in baseline], 'control restart replaced browser participants')
                report['phases'].append({'name': 'control-restarted-lease-renewed', **progress})
                browser.stop()
                browser = None
            nodes[c['node_id']][1].stop()
            manage(rooms[2], 'participants', expected=503)
            print('PASS two-node meeting management, readiness, lease expiry/recovery, epochs and control restart')
            if media_node:
                report['passed'] = True
                print('PASS real browser audio/video continues across control outage and lease expiry')
        except Exception as error:
            report['error'] = str(error)
            for process in processes:
                print(process.log_path.name + ':\n' + process.log_path.read_text(errors='replace')[-2500:])
            if (directory / 'browser.log').exists():
                print('browser.log:\n' + (directory / 'browser.log').read_text(errors='replace')[-2500:])
            raise
        finally:
            failed = sys.exc_info()[0] is not None
            cleanup_errors = []
            if browser:
                try:
                    browser.stop()
                except Exception as error:
                    cleanup_errors.append(error)
            for client in clients:
                client.close()
            for process in reversed(processes):
                try:
                    process.stop()
                except Exception as error:
                    cleanup_errors.append(error)
            if media_report:
                destination = Path(media_report)
                destination.parent.mkdir(parents=True, exist_ok=True)
                if cleanup_errors:
                    report['passed'] = False
                    report['cleanup_errors'] = [str(error) for error in cleanup_errors]
                destination.write_text(json.dumps(report, indent=2) + '\n')
            if cleanup_errors and not failed:
                raise cleanup_errors[0]


def verify_room_recording(manage, observer, room, other_room, publisher, nodes, node_id):
    output = Path(nodes[node_id][0]['recording_directory'])
    target = {'publisher_id': publisher}
    check(not list(output.iterdir()), 'published media was recorded before the HTTP request')
    rejected = observer.request(dict(type='start_recording', **target))
    check(rejected.get('type') == 'error', 'WebSocket started a cluster recording')
    cross_room = manage(other_room, 'recordings/start', target, 404)
    check(cross_room.get('code') == 'participant_not_found', 'recording crossed room boundaries')
    started = manage(room, 'recordings/start', target)
    check(started.get('type') == 'recording_started' and started.get('publisher_id') == publisher,
        'HTTP recording failed to start')
    recording_id = started['recording_id']
    check(manage(room, 'recordings/start', target)['recording_id'] == recording_id,
        'retry created a duplicate recording')
    eventually(lambda: observer.request({'type': 'get_recording', 'recording_id': recording_id}).get('status') == 'recording')
    stopped = observer.request({'type': 'stop_recording', 'recording_id': recording_id})
    check(stopped.get('status') == 'completed' and stopped.get('files'), f'recording did not finish: {stopped}')
    ffmpeg = shutil.which('ffmpeg')
    for file in stopped['files']:
        path = output / file
        with path.open('rb') as mp4:
            check(mp4.read(8)[4:] == b'ftyp', 'recording did not produce an MP4 on the assigned SFU')
        if ffmpeg:
            subprocess.run([ffmpeg, '-v', 'error', '-xerror', '-i', str(path), '-map', '0:v:0',
                '-f', 'null', '-'], check=True, timeout=15)
    for other_id, (node, _) in nodes.items():
        if other_id != node_id:
            check(not list(Path(node['recording_directory']).iterdir()), 'other SFU wrote the recording')
    print('PASS HTTP recording, room isolation, idempotent retry and MP4 output', flush=True)


def verify_agent_dispatch(public, internal, directory, env, processes, agent_worker, owner, rooms):
    sessions = '/api/v1/agent-sessions'
    heartbeat = '/internal/v1/agent-workers/heartbeat'

    def wait_running(session_id):
        def running():
            session = post(public, sessions + '/get', {'session_id': session_id}, owner)
            check(session['state'] != 'failed', f'Agent join failed: {session}')
            return session if session['state'] == 'running' else None
        return eventually(running)

    def launch_worker(name):
        worker_env = dict(env, PACKETIA_AGENT_CONTROL_URL=internal, PACKETIA_AGENT_MAX_SESSIONS='1',
                          PACKETIA_AGENT_ASR_ADDRESS='')
        worker = Process(agent_worker, name, {}, directory, worker_env, worker_address=f'127.0.0.1:{port()}')
        processes.append(worker)
        return worker

    def wait_dispatch(room):
        def available():
            reply = post(public, sessions, {'room_id': room}, owner, expected=None)
            if 'session_id' in reply:
                return reply
            check(reply.get('error', {}).get('code') == 'agent_unavailable', f'Unexpected dispatch response: {reply}')
        return wait_running(eventually(available)['session_id'])

    post(internal, heartbeat, {'address': '127.0.0.1:50051', 'capacity': 1}, owner, 401)
    post(internal, heartbeat, {'address': '192.0.2.1:50051', 'capacity': 1}, env['PACKETIA_AGENT_RPC_TOKEN'], 400)
    post(public, sessions, {'room_id': rooms[0]}, owner, 503)
    first = launch_worker('agent-worker-first')
    first_session = wait_dispatch(rooms[0])
    post(public, sessions, {'room_id': rooms[1]}, owner, 503)
    launch_worker('agent-worker-second')
    second_session = wait_dispatch(rooms[1])
    post(public, sessions, {'room_id': rooms[2]}, owner, 503)

    first_job = {'session_id': first_session['session_id']}
    post(public, sessions + '/stop', first_job, owner)
    eventually(lambda: post(public, sessions + '/get', first_job, owner, expected=None)
               .get('error', {}).get('code') == 'agent_not_found')
    # The second Worker remains full. Pause the first Worker to test lease expiry
    # without a graceful capacity-zero notification.
    first.process.send_signal(signal.SIGSTOP)
    try:
        time.sleep(6.25)
        unavailable = post(public, '/api/v1/rooms', {'auto_start_agent': True}, owner, 201)
        check(unavailable.get('agent_error') == 'agent_unavailable', 'Expired Worker accepted a dispatch')
        post(public, '/api/v1/room-admissions', {'room_id': unavailable['room_id']}, owner)
    finally:
        first.process.send_signal(signal.SIGCONT)

    created = eventually(lambda: auto_started_room(public, owner))
    agent = wait_running(created['agent_session']['session_id'])
    member = post(public, '/api/v1/rooms/participant',
                  {'room_id': created['room_id'], 'participant_id': agent['participant_id']}, owner)
    check(member['participant']['subject_id'] == agent['agent_id'], 'Auto-started Agent joined the wrong room')
    check(post(public, sessions + '/get', {'session_id': second_session['session_id']}, owner)['state'] == 'running',
          'First Worker lease expiry affected the second Worker')

    job = {'session_id': agent['session_id']}
    room = {'room_id': created['room_id']}
    admissions = '/api/v1/room-admissions'
    old_assignment = post(public, admissions, room, owner)['assignment_id']
    first.stop()

    def failed_session():
        current = post(public, sessions + '/get', job, owner)
        return current if current['state'] == 'failed' else None

    check(eventually(failed_session).get('error') == 'agent_worker_unavailable',
          'Worker exit did not fail the auto-started session')
    refused = post(public, sessions, room, owner, 503)
    check(refused['error']['code'] == 'agent_unavailable' and failed_session(),
          'Unavailable replacement lost the previous failure')

    # The Agent was the last participant. Wait for the SFU to release its old room assignment.
    eventually(lambda: post(public, admissions, room, owner)['assignment_id'] != old_assignment)
    launch_worker('agent-worker-replacement')
    replacement = wait_dispatch(room['room_id'])
    member = post(public, '/api/v1/rooms/participant',
                  {**room, 'participant_id': replacement['participant_id']}, owner)
    check(replacement['session_id'] != job['session_id'] and member['participant']['subject_id'] == replacement['agent_id'],
          'Replacement Agent did not join the original room')
    post(public, sessions + '/get', job, owner, 404)
    post(public, sessions, room, owner, 409)
    print('PASS Agent Worker registration, capacity, lease expiry, automatic room dispatch and failed session retry')


def auto_started_room(public, owner):
    room = post(public, '/api/v1/rooms', {'auto_start_agent': True}, owner, 201)
    if 'agent_session' in room:
        return room
    check(room.get('agent_error') == 'agent_unavailable', f'Unexpected automatic dispatch response: {room}')
    post(public, '/api/v1/rooms/end', {'room_id': room['room_id']}, owner)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--control', required=True)
    parser.add_argument('--sfu', required=True)
    parser.add_argument('--agent-worker', help='Use a separate gRPC Agent Worker process')
    parser.add_argument('--agent-voice', action='store_true', help='Start a voice job without publishing audio')
    parser.add_argument('--agent-worker-registry', action='store_true', help='Verify dispatch to registered Workers')
    parser.add_argument('--media-node', help='Node.js executable; enable the optional Playwright audio/video check')
    parser.add_argument('--media-report', help='Write browser counters without credentials or SDP (requires --media-node)')
    args = parser.parse_args()
    if args.media_report and not args.media_node:
        parser.error('--media-report requires --media-node')
    if args.agent_worker_registry and not args.agent_worker:
        parser.error('--agent-worker-registry requires --agent-worker')
    if args.agent_voice and (not args.agent_worker or args.agent_worker_registry or args.media_node):
        parser.error('--agent-voice requires a fixed Worker without browser media')
    run(args.control, args.sfu, args.media_node, args.media_report, args.agent_worker, args.agent_worker_registry,
        args.agent_voice)
