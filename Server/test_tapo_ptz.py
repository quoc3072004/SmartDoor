import time
from onvif import ONVIFCamera

cam = ONVIFCamera("192.168.1.31", 2020, "quocnguyeniuh", "147852369quoc")
media = cam.create_media_service()
ptz = cam.create_ptz_service()
profile = media.GetProfiles()[0]

req = ptz.create_type("ContinuousMove")
req.ProfileToken = profile.token
req.Velocity = {"PanTilt": {"x": -0.5, "y": 0}}   # quay trái
ptz.ContinuousMove(req)
time.sleep(0.3)
ptz.Stop({"ProfileToken": profile.token})
print("OK")