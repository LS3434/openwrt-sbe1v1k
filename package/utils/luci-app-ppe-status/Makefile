# SPDX-License-Identifier: GPL-2.0-or-later

include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-ppe-status
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later
PKG_MAINTAINER:=Łukasz Szczur <lukasz2317@gmail.com>

include $(INCLUDE_DIR)/package.mk

define Package/luci-app-ppe-status
  SECTION:=luci
  CATEGORY:=LuCI
  SUBMENU:=3. Applications
  TITLE:=Qualcomm PPE usage on the status page
  DEPENDS:=@TARGET_qualcommbe +luci-mod-status +rpcd-mod-ucode +ucode-mod-fs
  PKGARCH:=all
endef

define Package/luci-app-ppe-status/description
  Shows on the LuCI overview page how many flows the packet engine (PPE)
  forwards in hardware, and how full its flow table is.
endef

define Build/Compile
endef

define Package/luci-app-ppe-status/install
	$(INSTALL_DIR) $(1)/www/luci-static/resources/view/status/include
	$(INSTALL_DATA) ./files/15_ppe.js \
		$(1)/www/luci-static/resources/view/status/include/
	$(INSTALL_DIR) $(1)/usr/share/rpcd/ucode
	$(INSTALL_DATA) ./files/ppe-status.uc $(1)/usr/share/rpcd/ucode/
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./files/luci-app-ppe-status.json \
		$(1)/usr/share/rpcd/acl.d/
endef

define Package/luci-app-ppe-status/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/rpcd reload 2>/dev/null
}
exit 0
endef

$(eval $(call BuildPackage,luci-app-ppe-status))
