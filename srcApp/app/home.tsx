import { router } from 'expo-router';
import { useContext, useEffect } from 'react';
import {
  ScrollView,
  StyleSheet,
  Text,
  TouchableOpacity,
  View,
} from 'react-native';
import { AuthContext } from '../contexts/AuthContext';

export default function HomeScreen() {
  const { user, isAdmin, doorStatus, alerts, refreshDoorStatus } =
    useContext(AuthContext);

  useEffect(() => {
    refreshDoorStatus();
  }, []);

  const isOpen = doorStatus === 'OPEN';

  return (
    <View style={styles.screen}>
      <View style={styles.glow} />

      {/* flexGrow: vừa đủ một màn hình; chỉ cuộn nếu điện thoại quá nhỏ */}
      <ScrollView
        style={styles.container}
        contentContainerStyle={styles.content}
        showsVerticalScrollIndicator={false}
        bounces={false}
        overScrollMode="never"
      >
        {/* ===== Phần đầu ===== */}
        <View style={styles.header}>
          <View>
            <Text style={styles.logo}>⌂ Smart Door</Text>
            <Text style={styles.hello}>Xin chào,</Text>
            <Text style={styles.name}>{user?.fullName || 'User'}</Text>
            <Text style={styles.role}>{isAdmin ? 'Admin' : 'User'}</Text>
          </View>

          <TouchableOpacity
            style={styles.roundButton}
            onPress={() => router.push('/profile')}
          >
            <Text style={styles.roundIcon}>⚙</Text>
          </TouchableOpacity>
        </View>

        {/* ===== Trạng thái cửa ===== */}
        <View style={styles.statusCard}>
          <View style={[styles.lockCircle, isOpen && styles.lockCircleOpen]}>
            <Text style={styles.lockIcon}>{isOpen ? '🔓' : '🔒'}</Text>
          </View>

          <View style={styles.statusInfo}>
            <Text style={styles.statusLabel}>Trạng thái cửa</Text>
            <Text style={[styles.statusValue, isOpen && styles.openText]}>
              {isOpen ? 'Cửa đang mở' : 'Cửa đang đóng'}
            </Text>
          </View>
        </View>

        {/* ===== Camera Monitor (admin, full chiều ngang) ===== */}
        {isAdmin && (
          <TouchableOpacity
            style={styles.cameraCard}
            onPress={() => router.push('/camera-monitor')}
          >
            <View style={styles.cameraIcon}>
              <Text style={styles.cameraIconText}>▶</Text>
            </View>

            <View style={styles.cameraInfo}>
              <Text style={styles.actionTitle}>Camera Monitor</Text>
              <Text style={styles.actionDesc}>Xem trực tiếp từ camera</Text>
            </View>

            <Text style={styles.chevron}>›</Text>
          </TouchableOpacity>
        )}

        {/* ===== Lưới chức năng 2 x 2 ===== */}
        <View style={styles.grid}>
          <View style={styles.row}>
            <TouchableOpacity
              style={styles.actionCard}
              onPress={() => router.push('/face-unlock')}
            >
              <View style={styles.actionIcon}>
                <Text style={styles.actionIconText}>◉</Text>
              </View>
              <View>
                <Text style={styles.actionTitle}>Face Unlock</Text>
                <Text style={styles.actionDesc}>Mở cửa bằng khuôn mặt</Text>
              </View>
            </TouchableOpacity>

            <TouchableOpacity
              style={styles.actionCard}
              onPress={() => router.push('/history')}
            >
              <View style={styles.actionIcon}>
                <Text style={styles.actionIconText}>◷</Text>
              </View>
              <View>
                <Text style={styles.actionTitle}>History</Text>
                <Text style={styles.actionDesc}>Xem lịch sử truy cập</Text>
              </View>
            </TouchableOpacity>
          </View>

          {isAdmin && (
            <View style={styles.row}>
              <TouchableOpacity
                style={styles.actionCard}
                onPress={() => router.push('/qr-management')}
              >
                <View style={styles.actionIcon}>
                  <Text style={styles.actionIconText}>▦</Text>
                </View>
                <View>
                  <Text style={styles.actionTitle}>Send Key</Text>
                  <Text style={styles.actionDesc}>Tạo QR gửi cho khách</Text>
                </View>
              </TouchableOpacity>

              <TouchableOpacity
                style={styles.actionCard}
                onPress={() => router.push('/alert-log')}
              >
                {alerts.length > 0 && (
                  <View style={styles.badge}>
                    <Text style={styles.badgeText}>
                      {alerts.length > 9 ? '9+' : alerts.length}
                    </Text>
                  </View>
                )}

                <View style={styles.actionIcon}>
                  <Text style={styles.actionIconText}>!</Text>
                </View>
                <View>
                  <Text style={styles.actionTitle}>Alerts</Text>
                  <Text style={styles.actionDesc}>Xem cảnh báo bảo mật</Text>
                </View>
              </TouchableOpacity>
            </View>
          )}
        </View>
      </ScrollView>
    </View>
  );
}

const styles = StyleSheet.create({
  screen: {
    flex: 1,
    backgroundColor: '#020707',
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
  container: {
    flex: 1,
  },
  content: {
    flexGrow: 1,
    paddingTop: 50,
    paddingHorizontal: 22,
    paddingBottom: 24,
  },

  // ----- Header -----
  header: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'flex-start',
    marginBottom: 18,
  },
  logo: {
    color: '#49F2E4',
    fontSize: 18,
    fontWeight: '900',
    marginBottom: 14,
  },
  hello: {
    color: '#EAFDFC',
    fontSize: 18,
    fontWeight: '500',
  },
  name: {
    color: '#49F2E4',
    fontSize: 32,
    fontWeight: '900',
    marginTop: 2,
  },
  role: {
    color: '#A8BDBC',
    marginTop: 4,
    fontSize: 13,
    fontWeight: '700',
  },
  roundButton: {
    width: 48,
    height: 48,
    borderRadius: 24,
    backgroundColor: 'rgba(255,255,255,0.08)',
    borderWidth: 1,
    borderColor: 'rgba(255,255,255,0.14)',
    alignItems: 'center',
    justifyContent: 'center',
  },
  roundIcon: {
    color: '#fff',
    fontSize: 20,
  },

  // ----- Trạng thái cửa -----
  statusCard: {
    flexDirection: 'row',
    alignItems: 'center',
    height: 88,
    backgroundColor: 'rgba(14,38,36,0.84)',
    borderRadius: 26,
    paddingHorizontal: 18,
    borderWidth: 1,
    borderColor: 'rgba(102,255,239,0.16)',
    marginBottom: 12,
  },
  lockCircle: {
    width: 56,
    height: 56,
    borderRadius: 28,
    backgroundColor: 'rgba(67,242,228,0.12)',
    borderWidth: 1,
    borderColor: 'rgba(67,242,228,0.38)',
    alignItems: 'center',
    justifyContent: 'center',
    marginRight: 16,
  },
  lockCircleOpen: {
    backgroundColor: 'rgba(34,197,94,0.14)',
    borderColor: 'rgba(34,197,94,0.45)',
  },
  lockIcon: {
    fontSize: 26,
  },
  statusInfo: {
    flex: 1,
  },
  statusLabel: {
    color: '#A8BDBC',
    fontSize: 12,
    fontWeight: '700',
  },
  statusValue: {
    color: '#49F2E4',
    fontSize: 22,
    fontWeight: '900',
    marginTop: 3,
  },
  openText: {
    color: '#22C55E',
  },

  // ----- Camera Monitor -----
  cameraCard: {
    flexDirection: 'row',
    alignItems: 'center',
    height: 88,
    backgroundColor: 'rgba(73,242,228,0.12)',
    borderRadius: 26,
    paddingHorizontal: 18,
    borderWidth: 1,
    borderColor: 'rgba(73,242,228,0.38)',
    marginBottom: 12,
  },
  cameraIcon: {
    width: 56,
    height: 56,
    borderRadius: 28,
    backgroundColor: 'rgba(72,239,228,0.18)',
    alignItems: 'center',
    justifyContent: 'center',
    marginRight: 16,
  },
  cameraIconText: {
    color: '#49F2E4',
    fontSize: 22,
    fontWeight: '900',
  },
  cameraInfo: {
    flex: 1,
  },
  chevron: {
    color: '#49F2E4',
    fontSize: 32,
    fontWeight: '900',
    marginLeft: 8,
  },

  // ----- Lưới 2 x 2 -----
  grid: {
    flex: 1,
    gap: 12,
  },
  row: {
    flex: 1,
    flexDirection: 'row',
    gap: 12,
    minHeight: 112,
    maxHeight: 190,
  },
  actionCard: {
    flex: 1,
    justifyContent: 'space-between',
    backgroundColor: 'rgba(19,45,42,0.88)',
    borderRadius: 24,
    padding: 16,
    borderWidth: 1,
    borderColor: 'rgba(255,255,255,0.11)',
  },
  actionIcon: {
    width: 44,
    height: 44,
    borderRadius: 22,
    backgroundColor: 'rgba(72,239,228,0.18)',
    alignItems: 'center',
    justifyContent: 'center',
  },
  actionIconText: {
    color: '#49F2E4',
    fontSize: 20,
    fontWeight: '900',
  },
  actionTitle: {
    color: '#FFFFFF',
    fontSize: 16,
    fontWeight: '900',
  },
  actionDesc: {
    color: '#9CA3AF',
    marginTop: 4,
    lineHeight: 17,
    fontSize: 12,
  },

  // ----- Huy hiệu số cảnh báo -----
  badge: {
    position: 'absolute',
    top: 12,
    right: 12,
    minWidth: 22,
    height: 22,
    borderRadius: 11,
    paddingHorizontal: 6,
    backgroundColor: '#EF4444',
    alignItems: 'center',
    justifyContent: 'center',
  },
  badgeText: {
    color: '#fff',
    fontSize: 11,
    fontWeight: '900',
  },
});
