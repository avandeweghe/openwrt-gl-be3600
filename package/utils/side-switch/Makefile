#
# side-switch: give the GL.iNet Slate 7 (GL-BE3600) slide switch a job.
# The switch is gpio-keys BTN_0 (EV_SW) on GPIO35; procd runs
# /etc/rc.button/BTN_0 when it moves.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=side-switch
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define Package/side-switch
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Slide switch action for the GL.iNet Slate 7
  DEPENDS:=@TARGET_qualcommbe_ipq53xx
  PKGARCH:=all
endef

define Package/side-switch/description
  Turns the Slate 7's side slide switch into an on/off control. With
  action 'tailscale' (the default) the ON position starts the Tailscale
  service and enables it at boot; the other position stops and disables it.
  The ON position (back or front) is set in /etc/config/side-switch. The
  position is applied again at boot, in case it moved while powered off.
endef

define Package/side-switch/conffiles
/etc/config/side-switch
endef

define Build/Compile
endef

define Package/side-switch/install
	$(INSTALL_DIR) $(1)/usr/libexec $(1)/etc/rc.button $(1)/etc/init.d $(1)/etc/config
	$(INSTALL_BIN) ./files/side-switch.sh $(1)/usr/libexec/side-switch
	$(INSTALL_BIN) ./files/BTN_0 $(1)/etc/rc.button/BTN_0
	$(INSTALL_BIN) ./files/side-switch.init $(1)/etc/init.d/side-switch
	$(INSTALL_CONF) ./files/side-switch.config $(1)/etc/config/side-switch
endef

$(eval $(call BuildPackage,side-switch))
