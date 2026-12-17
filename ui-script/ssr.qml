import QtQuick 1.0

Item {
    Rectangle {
        id: mask
        x: 0
        width: sceneWidth
        height: sceneHeight
        color: "black"
        opacity: 0
        z: 990
    }
	
	Image {
		id: flicker_mask
        x: 0
        width: sceneWidth
        height: sceneHeight
		visible: false
		fillMode: Image.PreserveAspectCrop
		source: "../image/animate/ssrBg.jpg"
		z: 990.5
		opacity: 1
	}

    Image {
        id: heroPic
        x: -1000
        y: sceneHeight / 2 - 350
        fillMode: Image.PreserveAspectFit
        source: "../image/animate/" + hero + ".png"
        scale: 0.3
        z: 991
    }

	FontLoader { id: fixedFont; source: "../font/NZBZ.ttf" }

    Text {
        id: text
        color: "white"
        text: skill
        font.family: fixedFont.name//"LiSu"
        style: Text.Outline
        font.pointSize: 900
        opacity: 0
        z: 999
        x: sceneWidth / 2
        y: sceneHeight / 2
    }
	
    //skill animation
    ParallelAnimation {
        id: step1
        running: true
        PropertyAnimation {
            target: heroPic
            property: "x"
            to: tableWidth / 2 - 500
            duration: 600
            easing.type: Easing.OutQuad
        }
        PropertyAnimation{
            target: mask
            property: "opacity"
            to: 0.7
            duration: 880
        }
        onCompleted: {
            heroPic.visible = false
            flicker_mask.visible = true
            pause3.start()
        }
    }
	
    PauseAnimation {
        id: pause3
        duration: 20
        onCompleted: {
            //flicker_mask.visible = false
            heroPic.visible = true
            step2.start()
        }
    }
    SequentialAnimation {
        id: step2
        onCompleted: {
            container.visible = false
            container.animationCompleted()
        }

        PropertyAnimation {
            id: zoom_in
            target: heroPic
            easing.overshoot: 6.252
            easing.type: Easing.OutBack
            property: "scale"
            to: 1.0
            duration: 800
        }
        ParallelAnimation {
            PropertyAnimation {
                target: text
                property: "opacity"
                to: 1.0
                duration: 800
            }
            PropertyAnimation {
                target: text
                property: "font.pointSize"
                to: 90
                duration: 800
            }
        }
        PauseAnimation { duration: 1700 }
    }
	//skill animation end

	//ssr animation
	//感谢Notify大神
	Image {
		id: heroCard
        opacity: 0
		rotation: 10
		height: 292
        scale: 1.5
        x: tableWidth / 2
        y: sceneHeight / 2 - 160
		z: 992
	}
	
	Image {
		property int currentImage: 0
		id: heroCardBg
		rotation: 10
		width: 412
		source: "../image/animate/mvp" + currentImage + ".png"
		x: heroCard.x - 121
        y: heroCard.y - 90
		scale: 1.5
		z: 991
		visible: false
		NumberAnimation on currentImage {
			from: 0
			to: 7
			loops: Animation.Infinite
			duration: 800
        }
	}

	Image {
		id: ssrText //mvpText
		source: "../image/animate/ssr.png" //mvp.png"
		scale: 1.6
        opacity: 0
        x: sceneWidth / 2 - 460
        y: sceneHeight / 2 - 260
		z: 1000
	}

	Image {
		id: ssrNew
		source: "../image/animate/ssrNew.png"
        opacity: 0
        x: tableWidth / 2 + 400
        y: sceneHeight / 8
		z: 1000
		visible: false
	}

    ParallelAnimation {
        id: ssrstep1 //mvpstep1
        running: true
		PropertyAnimation {
			target: heroCard
			property: "x"
			to: tableWidth / 2 + 400
			duration: 400
			easing.type: Easing.OutQuad
			easing.overshoot: 3
		}
		PropertyAnimation {
			target: heroCard
			property: "opacity"
			to: 1
			duration: 400
		}
        PropertyAnimation {
            target: ssrText //mvpText
            property: "opacity"
            to: 1
            duration: 400
        }
		PropertyAnimation {
            target: ssrNew
            property: "opacity"
            to: 1
            duration: 400
        }
        /*PropertyAnimation{
            target: mask
            property: "opacity"
            to: 0.7
            duration: 880
        }*/
        onCompleted: {
			text.x = text.x - 150
			text.y = text.y + 150
            ssrstep2.start() //mvpstep2.start()
			heroCardBg.visible = true
        }
    }

    SequentialAnimation {
        id: ssrstep2 //mvpstep2
        onCompleted: {
            container.visible = false
            container.animationCompleted()
        }

        ParallelAnimation {
			
            PropertyAnimation {
                target: text
                property: "opacity"
                to: 1.0
                duration: 500
            }
            PropertyAnimation {
                target: text
                property: "font.pointSize"
                to: 90
                duration: 500
            }
        }

        PauseAnimation { duration: 2000 } //3000

    }

    Component.onCompleted: {
		var arr = hero.split(":")
		heroCard.source = "../image/generals/card/" + arr[1] + ".jpg"
		if (arr[2] == "new") {
			ssrNew.visible = true
		}
        step1.start()
    }
}
