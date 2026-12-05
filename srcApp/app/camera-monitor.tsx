import { router } from 'expo-router';
import { useCallback, useContext, useEffect, useRef, useState } from 'react';
import {
  ActivityIndicator,
  AppState,
  StyleSheet,
  Text,
  TouchableOpacity,
  View,
} from 'react-native';
import { WebView } from 'react-native-webview';
import NeoBack from '../components/NeoBack';
import { neo } from '../constants/neolock';
import { AuthContext } from '../contexts/AuthContext';
import { API_BASE_URL, apiRequest } from '../services/api';

type Phase = 'connecting' | 'live' | 'ended' | 'error';
type TapoDirection = 'left' | 'right' | 'up' | 'down';

type CameraStatus = {
  state: 'idle' | 'starting' | 'streaming' | 'stopping' | 'offline';
  source?: 'tapo' | 'esp32cam';
  requested_mode: string;
  actual_mode: string;
  device_online: boolean;
  session_seconds_left: number;
  frame_age_ms: number | null;
  last_error: string | null;
};

const HEARTBEAT_MS = 10000;
const START_TIMEOUT_MS = 20000;

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

function formatTime(total: number) {
  const m = Math.floor(total / 60);
  const s = total % 60;
  return `${m}:${s.toString().padStart(2, '0')}`;
}

export default function CameraMonitorScreen() {
  const { token } = useContext(AuthContext);

  const [phase, setPhase] = useState<Phase>('connecting');
  const [message, setMessage] = useState('Đang bật camera...');
  const [streamUrl, setStreamUrl] = useState<string | null>(null);
  const [remaining, setRemaining] = useState(0);
  const [source, setSource] = useState<string>('esp32cam');

  const [ptzBusy, setPtzBusy] = useState(false);
  const [ptzMessage, setPtzMessage] = useState('');

  const tokenRef = useRef(token);
  const cancelledRef = useRef(false);
  const deadlineRef = useRef(0);

  tokenRef.current = token;

  const sendStop = useCallback(async () => {
    if (!tokenRef.current) return;

    try {
      await apiRequest(
        '/camera/stop',
        { method: 'POST', timeoutMs: 5000 },
        tokenRef.current
      );
    } catch {
      // Server vẫn tự tắt khi lease hết hạn, nên bỏ qua lỗi mạng ở đây.
    }
  }, []);

  const movePtz = useCallback(async (direction: TapoDirection) => {
    if (!tokenRef.current || ptzBusy) return;

    setPtzBusy(true);
    setPtzMessage('');

    try {
      await apiRequest(
        '/camera/ptz/move',
        {
          method: 'POST',
          timeoutMs: 10000,
          body: JSON.stringify({
            direction,
            step: 1,
          }),
        },
        tokenRef.current
      );
    } catch (e: any) {
      setPtzMessage(e?.message || 'Không thể điều khiển camera.');
    } finally {
      setPtzBusy(false);
    }
  }, [ptzBusy]);

  const applyStatus = useCallback((st: CameraStatus) => {
    deadlineRef.current = Date.now() + st.session_seconds_left * 1000;
    setRemaining(st.session_seconds_left);
    if (st.source) setSource(st.source);
  }, []);

  const start = useCallback(async () => {
    const tk = tokenRef.current;

    if (!tk) {
      setPhase('error');
      setMessage('Bạn chưa đăng nhập.');
      return;
    }

    cancelledRef.current = false;
    setPhase('connecting');
    setMessage('Đang bật camera...');
    setStreamUrl(null);

    try {
      await apiRequest('/camera/start', { method: 'POST' }, tk);

      const deadline = Date.now() + START_TIMEOUT_MS;

      while (Date.now() < deadline) {
        if (cancelledRef.current) return;

        const st: CameraStatus = await apiRequest('/camera/status', {}, tk);

        if (st.state === 'streaming') {
          const t = await apiRequest('/camera/stream-token', { method: 'POST' }, tk);

          if (cancelledRef.current) return;

          applyStatus(st);
          setStreamUrl(
            `${API_BASE_URL}/camera/stream?token=${encodeURIComponent(t.token)}`
          );
          setPhase('live');
          return;
        }

        if (st.state === 'offline') {
          throw new Error(st.last_error || 'Camera đang offline.');
        }

        // Server đã hủy yêu cầu (ví dụ thiết bị báo lỗi khởi tạo camera).
        if (st.state === 'idle') {
          throw new Error(st.last_error || 'Camera không khởi động được.');
        }

        setMessage('Đang chờ camera sẵn sàng...');
        await sleep(1000);
      }

      throw new Error('Camera không phản hồi. Vui lòng thử lại.');
    } catch (e: any) {
      if (cancelledRef.current) return;

      setPhase('error');
      setMessage(e?.message || 'Không thể bật camera.');
      sendStop();
    }
  }, [applyStatus, sendStop]);

  // Mở màn hình -> bật camera. Rời màn hình -> tắt camera.
  useEffect(() => {
    start();

    return () => {
      cancelledRef.current = true;
      sendStop();
    };
  }, [start, sendStop]);

  // Heartbeat gia hạn lease và phát hiện phiên bị server/thiết bị kết thúc.
  useEffect(() => {
    if (phase !== 'live') return;

    const id = setInterval(async () => {
      try {
        const st: CameraStatus = await apiRequest(
          '/camera/heartbeat',
          { method: 'POST', timeoutMs: 8000 },
          tokenRef.current
        );

        applyStatus(st);

        if (st.state === 'offline') {
          setPhase('ended');
          setMessage(st.last_error || 'Mất kết nối với camera.');
        } else if (st.state !== 'streaming' && st.state !== 'starting') {
          setPhase('ended');
          setMessage(
            st.last_error || 'Phiên giám sát đã kết thúc (hết thời gian tối đa).'
          );
        }
      } catch {
        // Lỗi mạng tạm thời: thử lại ở lần sau. Nếu mất lâu server sẽ tự tắt.
      }
    }, HEARTBEAT_MS);

    return () => clearInterval(id);
  }, [phase, applyStatus]);

  // Đếm ngược thời gian còn lại của phiên.
  useEffect(() => {
    if (phase !== 'live') return;

    const id = setInterval(() => {
      setRemaining(
        Math.max(0, Math.round((deadlineRef.current - Date.now()) / 1000))
      );
    }, 1000);

    return () => clearInterval(id);
  }, [phase]);

  // Ra nền thì tắt camera ngay, không chờ hết lease.
  useEffect(() => {
    const sub = AppState.addEventListener('change', (state) => {
      if (state === 'background' && phase === 'live') {
        sendStop();
        setStreamUrl(null);
        setPhase('ended');
        setMessage('Đã tắt camera khi ứng dụng chạy nền.');
      }
    });

    return () => sub.remove();
  }, [phase, sendStop]);

  const stopAndClose = async () => {
    cancelledRef.current = true;
    await sendStop();
    router.back();
  };

  const html = streamUrl
    ? `<!doctype html><html><head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<style>
html,body{margin:0;height:100%;background:#000}
img{width:100%;height:100%;object-fit:contain}
</style></head><body>
<img id="v" src="${streamUrl}"/>
<script>
document.getElementById('v').onerror=function(){
  window.ReactNativeWebView && window.ReactNativeWebView.postMessage('stream_error');
};
</script>
</body></html>`
    : '';

  return (
    <View style={styles.screen}>
      <View style={styles.glow} />

      <View style={styles.content}>
        <NeoBack />

        <Text style={styles.title}>Camera Monitor</Text>
        <Text style={styles.subtitle}>Giám sát trực tiếp</Text>

        <View style={styles.videoBox}>
          {phase === 'live' && streamUrl ? (
            <WebView
              source={{ html, baseUrl: API_BASE_URL }}
              originWhitelist={['*']}
              style={styles.webview}
              scrollEnabled={false}
              bounces={false}
              onMessage={() => {
                setPhase('ended');
                setMessage('Mất luồng hình. Bấm "Bật lại" để thử lại.');
              }}
            />
          ) : (
            <View style={styles.placeholder}>
              {phase === 'connecting' ? (
                <ActivityIndicator color={neo.cyan} size="large" />
              ) : (
                <Text style={styles.placeholderIcon}>
                  {phase === 'error' ? '⚠' : '■'}
                </Text>
              )}
              <Text style={styles.placeholderText}>{message}</Text>
            </View>
          )}

          {phase === 'live' && (
            <View style={styles.liveBadge}>
              <View style={styles.liveDot} />
              <Text style={styles.liveText}>LIVE</Text>
            </View>
          )}
        </View>

        {phase === 'live' && (
          <Text style={styles.timer}>
            Tự động tắt sau {formatTime(remaining)}
          </Text>
        )}

        {phase === 'live' && source === 'tapo' && (
          <View style={styles.ptzContainer}>
            <Text style={styles.ptzTitle}>ĐIỀU KHIỂN CAMERA</Text>

            <View style={styles.ptzRow}>
              <TouchableOpacity
                style={[styles.ptzButton, ptzBusy && styles.ptzDisabled]}
                disabled={ptzBusy}
                onPress={() => movePtz('up')}
              >
                <Text style={styles.ptzArrow}>↑</Text>
              </TouchableOpacity>
            </View>

            <View style={styles.ptzRow}>
              <TouchableOpacity
                style={[styles.ptzButton, ptzBusy && styles.ptzDisabled]}
                disabled={ptzBusy}
                onPress={() => movePtz('left')}
              >
                <Text style={styles.ptzArrow}>←</Text>
              </TouchableOpacity>

              <View style={styles.ptzCenter}>
                <Text style={styles.ptzCenterText}>
                  {ptzBusy ? '...' : 'PTZ'}
                </Text>
              </View>

              <TouchableOpacity
                style={[styles.ptzButton, ptzBusy && styles.ptzDisabled]}
                disabled={ptzBusy}
                onPress={() => movePtz('right')}
              >
                <Text style={styles.ptzArrow}>→</Text>
              </TouchableOpacity>
            </View>

            <View style={styles.ptzRow}>
              <TouchableOpacity
                style={[styles.ptzButton, ptzBusy && styles.ptzDisabled]}
                disabled={ptzBusy}
                onPress={() => movePtz('down')}
              >
                <Text style={styles.ptzArrow}>↓</Text>
              </TouchableOpacity>
            </View>

            {ptzMessage !== '' && (
              <Text style={styles.ptzError}>{ptzMessage}</Text>
            )}

            <Text style={styles.ptzHint}>
              Nhấn các nút để xoay camera theo từng bước.
            </Text>
          </View>
        )}

        {source !== 'tapo' && (
          <View style={styles.notice}>
            <Text style={styles.noticeText}>
              Trong lúc giám sát, việc quét QR tại cửa tạm thời bị tắt. Hãy tắt
              camera khi xem xong.
            </Text>
          </View>
        )}

        {phase === 'live' || phase === 'connecting' ? (
          <TouchableOpacity style={styles.stopButton} onPress={stopAndClose}>
            <Text style={styles.stopText}>Tắt camera</Text>
          </TouchableOpacity>
        ) : (
          <TouchableOpacity style={styles.startButton} onPress={start}>
            <Text style={styles.startText}>Bật lại</Text>
          </TouchableOpacity>
        )}
      </View>
    </View>
  );
}

const styles = StyleSheet.create({
  screen: {
    flex: 1,
    backgroundColor: neo.bg,
  },
  glow: {
    position: 'absolute',
    top: -120,
    left: -100,
    width: 320,
    height: 320,
    borderRadius: 160,
    backgroundColor: 'rgba(73,242,228,0.16)',
  },
  content: {
    flex: 1,
    paddingTop: 58,
    paddingHorizontal: 22,
  },
  title: {
    color: neo.cyan,
    fontSize: 32,
    fontWeight: '900',
  },
  subtitle: {
    color: neo.sub,
    marginTop: 4,
    marginBottom: 20,
    fontSize: 14,
  },
  videoBox: {
    width: '100%',
    aspectRatio: 4 / 3,
    backgroundColor: '#000',
    borderRadius: 24,
    overflow: 'hidden',
    borderWidth: 1,
    borderColor: neo.border,
  },
  webview: {
    flex: 1,
    backgroundColor: '#000',
  },
  placeholder: {
    flex: 1,
    alignItems: 'center',
    justifyContent: 'center',
    padding: 20,
  },
  placeholderIcon: {
    color: neo.sub,
    fontSize: 38,
  },
  placeholderText: {
    color: neo.sub,
    marginTop: 14,
    textAlign: 'center',
    lineHeight: 20,
  },
  liveBadge: {
    position: 'absolute',
    top: 12,
    left: 12,
    flexDirection: 'row',
    alignItems: 'center',
    backgroundColor: 'rgba(0,0,0,0.55)',
    paddingHorizontal: 10,
    paddingVertical: 5,
    borderRadius: 14,
  },
  liveDot: {
    width: 8,
    height: 8,
    borderRadius: 4,
    backgroundColor: '#EF4444',
    marginRight: 6,
  },
  liveText: {
    color: '#fff',
    fontSize: 12,
    fontWeight: '900',
  },
  timer: {
    color: neo.sub,
    textAlign: 'center',
    marginTop: 12,
    fontSize: 13,
    fontWeight: '700',
  },
  notice: {
    backgroundColor: 'rgba(255,255,255,0.06)',
    borderRadius: 16,
    padding: 14,
    marginTop: 18,
  },
  noticeText: {
    color: neo.sub,
    fontSize: 12,
    lineHeight: 18,
  },
  stopButton: {
    backgroundColor: 'rgba(248,113,113,0.13)',
    borderColor: 'rgba(248,113,113,0.35)',
    borderWidth: 1,
    padding: 16,
    borderRadius: 18,
    marginTop: 18,
  },
  stopText: {
    color: '#FCA5A5',
    textAlign: 'center',
    fontWeight: '900',
    fontSize: 16,
  },
  startButton: {
    backgroundColor: 'rgba(73,242,228,0.16)',
    borderColor: 'rgba(73,242,228,0.4)',
    borderWidth: 1,
    padding: 16,
    borderRadius: 18,
    marginTop: 18,
  },
  startText: {
    color: neo.cyan,
    textAlign: 'center',
    fontWeight: '900',
    fontSize: 16,
  },
  ptzContainer: {
  marginTop: 20,
  padding: 16,
  backgroundColor: 'rgba(255,255,255,0.045)',
  borderRadius: 20,
  borderWidth: 1,
  borderColor: neo.border,
  alignItems: 'center',
},

ptzTitle: {
  color: neo.cyan,
  fontSize: 13,
  fontWeight: '900',
  letterSpacing: 1,
  marginBottom: 14,
},

ptzRow: {
  flexDirection: 'row',
  alignItems: 'center',
  justifyContent: 'center',
  gap: 14,
  marginBottom: 10,
},

ptzButton: {
  width: 58,
  height: 48,
  borderRadius: 14,
  backgroundColor: 'rgba(73,242,228,0.13)',
  borderWidth: 1,
  borderColor: 'rgba(73,242,228,0.35)',
  alignItems: 'center',
  justifyContent: 'center',
},

ptzArrow: {
  color: neo.cyan,
  fontSize: 27,
  fontWeight: '900',
},

ptzCenter: {
  width: 58,
  height: 48,
  borderRadius: 14,
  backgroundColor: 'rgba(255,255,255,0.06)',
  alignItems: 'center',
  justifyContent: 'center',
},

ptzCenterText: {
  color: neo.sub,
  fontWeight: '900',
  fontSize: 12,
},

ptzDisabled: {
  opacity: 0.4,
},

ptzError: {
  color: '#FCA5A5',
  fontSize: 12,
  textAlign: 'center',
  marginTop: 8,
},

ptzHint: {
  color: neo.sub,
  fontSize: 11,
  marginTop: 8,
  textAlign: 'center',
},
});
